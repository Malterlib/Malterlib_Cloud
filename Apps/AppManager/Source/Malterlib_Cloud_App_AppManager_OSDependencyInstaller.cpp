// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManagerApp.h"
#include "Malterlib_Cloud_App_AppManager_OSDependencyInstaller.h"

namespace NMib::NCloud::NAppManager
{
	using namespace NConcurrency;
	using namespace NContainer;
	using namespace NProcess;
	using namespace NStr;

	COSDependencyInstallerActor::COSDependencyInstallerActor(COptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	CStr COSDependencyInstallerActor::fsp_Fingerprint(CDependencies const &_Dependencies)
	{
		// Prefix each selector and package name with its length so separate entries cannot yield the same cache key.
		CStr Fingerprint;
		for (auto &Packages : _Dependencies)
		{
			auto &Selector = _Dependencies.fs_GetKey(Packages);
			Fingerprint += "{}:{}:"_f << Selector.f_GetLen() << Selector;
			for (auto &Package : Packages)
				Fingerprint += " {}:{}"_f << Package.f_GetLen() << Package;
			Fingerprint += "\n";
		}

		return Fingerprint;
	}

	// Install the matching dependencies and cache the declaration after success for the lifetime of this installer. On a cache miss, call
	// _fOnInstall if supplied before waiting for the package manager. Restarting an agent creates a fresh cache.
	TCFuture<void> COSDependencyInstallerActor::f_Install(CDependencies _Dependencies, TCActorFunctor<TCFuture<void> ()> _fOnInstall)
	{
		CStr Fingerprint = fsp_Fingerprint(_Dependencies);
		if (mp_InstalledFingerprints.f_FindEqual(Fingerprint))
			co_return {};

		if (_fOnInstall)
			co_await _fOnInstall();

		auto Turn = co_await mp_PackageManagerTurns.f_Sequence();

		if (mp_InstalledFingerprints.f_FindEqual(Fingerprint))
			co_return {};

		CAppManagerOSIdentity Identity;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Identity = co_await
				(
					g_Dispatch(BlockingActorCheckout) / []()
					{
						return fg_AppManager_GetOSIdentity();
					}
				)
			;
		}

		CStr Error;
		CAppManagerOSDependencyInstallScript InstallScript = fg_AppManager_GetOSDependencyInstallScript(Identity, _Dependencies, Error);
		if (!Error.f_IsEmpty())
			co_return DMibErrorInstance(fg_Move(Error));

		// Cache a valid declaration with no matching packages too, so another launch can skip the package manager turn.
		if (!InstallScript.m_Script.f_IsEmpty())
		{
			auto Admission = co_await mp_Options.m_fAdmitInstall();
			auto Result = co_await fp_RunInstallScript(InstallScript.f_ShellArguments()).f_Wrap();

			co_await fg_Exchange(Admission, nullptr)->f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to release the dependency install reservation");

			if (!Result)
				co_return Result.f_GetException();
		}

		mp_InstalledFingerprints[Fingerprint];

		co_return {};
	}

	TCFuture<void> COSDependencyInstallerActor::fp_RunInstallScript(TCVector<CStr> _ShellArguments)
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("/bin/sh", fg_Move(_ShellArguments), mp_Options.m_WorkingDirectory, {});
		LaunchParams.m_bMergeEnvironment = true;

		auto Result = co_await mp_Options.m_Launcher
			(
				&CProcessLauncherActor::f_LaunchEndedAtShutdown
				, CProcessLaunchActor::CSimpleLaunch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode)
			)
		;

		if (CStr Errors = Result.f_GetStdErr().f_Trim(); !Errors.f_IsEmpty())
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "OS dependency installer output. {}", Errors);

		co_return {};
	}

	// Hold the returned subscription while using the package manager. Other work sharing this installer waits for its release.
	TCFuture<CActorSubscription> COSDependencyInstallerActor::f_TakePackageManagerTurn()
	{
		co_return co_await mp_PackageManagerTurns.f_Sequence();
	}

	TCFuture<void> COSDependencyInstallerActor::fp_Destroy()
	{
		co_await fg_Move(mp_PackageManagerTurns).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to close the package manager sequencer");

		co_return {};
	}
}
