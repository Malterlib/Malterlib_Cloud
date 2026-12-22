// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	namespace
	{
		using namespace NMib::NStr;
		using namespace NMib::NContainer;

		CStr fg_UnquoteOSReleaseValue(CStr const &_Value)
		{
			CStr Value = _Value.f_Trim();
			if (Value.f_GetLen() >= 2 && (Value.f_StartsWith("\"") || Value.f_StartsWith("'")) && Value.f_Right(1) == Value.f_Left(1))
				Value = Value.f_Extract(1).f_Left(Value.f_GetLen() - 2);

			return Value;
		}

		bool fg_IsValidPackageName(CStr const &_Package)
		{
			// Reject hyphens at either end of a package name to prevent installer option or removal syntax.
			if (_Package.f_IsEmpty() || _Package.f_StartsWith("/") || _Package.f_StartsWith("-") || _Package.f_EndsWith("-"))
				return false;

			for (auto Char : _Package)
			{
				if (Char >= 'a' && Char <= 'z')
					continue;
				if (Char >= 'A' && Char <= 'Z')
					continue;
				if (Char >= '0' && Char <= '9')
					continue;
				if (Char == '@' || Char == '.' || Char == '_' || Char == '+' || Char == '-' || Char == ':')
					continue;

				if (Char == '/')
					continue;

				return false;
			}

			return true;
		}

		constexpr ch8 const gc_OSDependenciesAptScript[] =
			{
#embed "Scripts/OSDependencies_Apt.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_OSDependenciesDnfScript[] =
			{
#embed "Scripts/OSDependencies_Dnf.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_OSDependenciesApkScript[] =
			{
#embed "Scripts/OSDependencies_Apk.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_OSDependenciesPacmanScript[] =
			{
#embed "Scripts/OSDependencies_Pacman.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_OSDependenciesZypperScript[] =
			{
#embed "Scripts/OSDependencies_Zypper.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_OSDependenciesBrewScript[] =
			{
#embed "Scripts/OSDependencies_Brew.sh"
				, '\0'
			}
		;
	}

	CAppManagerOSIdentity fg_AppManager_ParseOSRelease(NStr::CStr const &_Contents)
	{
		using namespace NMib::NStr;

		CAppManagerOSIdentity Identity;

		for (auto &Line : _Contents.f_Split("\n"))
		{
			auto iEquals = Line.f_Find("=");
			if (iEquals < 0)
				continue;

			CStr Key = Line.f_Left(iEquals).f_Trim();
			CStr Value = fg_UnquoteOSReleaseValue(Line.f_Extract(iEquals + 1));

			if (Key == "ID")
				Identity.m_ID = Value.f_LowerCase();
			else if (Key == "ID_LIKE")
			{
				for (auto &Like : Value.f_Split(" "))
				{
					if (!Like.f_IsEmpty())
						Identity.m_Like.f_Insert(Like.f_LowerCase());
				}
			}
		}

		return Identity;
	}

	CAppManagerOSIdentity fg_AppManager_GetOSIdentity()
	{
		using namespace NMib::NStr;

#if defined(DPlatformFamily_macOS)
		return {.m_ID = "macos"};
#elif defined(DPlatformFamily_Windows)
		return {.m_ID = "windows"};
#else
		CStr Contents;

		for (auto *pPath : {"/etc/os-release", "/usr/lib/os-release"})
		{
			try
			{
				Contents = NFile::CFile::fs_ReadStringFromFile(CStr(pPath));
				break;
			}
			catch (NException::CException const &)
			{
			}
		}

		auto Identity = fg_AppManager_ParseOSRelease(Contents);
		if (Identity.m_ID.f_IsEmpty())
			Identity.m_ID = "linux";

		return Identity;
#endif
	}

	// Pass an explicit shell name before the package arguments. With sh -c, the first argument after the script becomes $0.
	NContainer::TCVector<NStr::CStr> CAppManagerOSDependencyInstallScript::f_ShellArguments() const
	{
		auto Arguments = NContainer::fg_CreateVector<NStr::CStr>("-ec", m_Script, "/bin/sh");
		Arguments.f_Insert(m_Packages);

		return Arguments;
	}

	// Return an empty script if no dependencies match the OS. Set o_Error when a matching list is invalid or has no supported installer.
	auto fg_AppManager_GetOSDependencyInstallScript
		(
			CAppManagerOSIdentity const &_Identity
			, NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> const &_Dependencies
			, NStr::CStr &o_Error
		)
		-> CAppManagerOSDependencyInstallScript
	{
		using namespace NMib::NStr;
		using namespace NMib::NContainer;

		o_Error = {};

		bool bLinux = _Identity.m_ID != "macos" && _Identity.m_ID != "windows";

		auto fMatchesIdentity = [&](CStr const &_Selector)
			{
				CStr Selector = _Selector.f_LowerCase();
				if (Selector == "*")
					return true;

				if (Selector == _Identity.m_ID)
					return true;

				if (bLinux && Selector == "linux")
					return true;

				for (auto &Like : _Identity.m_Like)
				{
					if (Selector == Like)
						return true;
				}

				return false;
			}
		;

		TCSet<CStr> Packages;
		for (auto &SelectorPackages : _Dependencies)
		{
			if (!fMatchesIdentity(_Dependencies.fs_GetKey(SelectorPackages)))
				continue;

			for (auto &Package : SelectorPackages)
				Packages[Package];
		}

		if (Packages.f_IsEmpty())
			return {};

		for (auto &Package : Packages)
		{
			if (!fg_IsValidPackageName(Package))
			{
				o_Error = fg_Format("'{}' is not a valid package name", Package);
				return {};
			}
		}

		auto fUsesManager = [&](CStr const &_ID)
			{
				if (_Identity.m_ID == _ID)
					return true;

				for (auto &Like : _Identity.m_Like)
				{
					if (Like == _ID)
						return true;
				}

				return false;
			}
		;

		auto fInstall = [&](ch8 const *_pScript) -> CAppManagerOSDependencyInstallScript
			{
				CAppManagerOSDependencyInstallScript Install;
				Install.m_Script = _pScript;
				for (auto &Package : Packages)
					Install.m_Packages.f_Insert(Package);

				return Install;
			}
		;

		if (fUsesManager("debian") || fUsesManager("ubuntu"))
			return fInstall(gc_OSDependenciesAptScript);

		if (fUsesManager("fedora") || fUsesManager("rhel") || fUsesManager("centos"))
			return fInstall(gc_OSDependenciesDnfScript);

		if (fUsesManager("alpine"))
			return fInstall(gc_OSDependenciesApkScript);

		if (fUsesManager("arch"))
		{
			// Use unqualified Arch package names because pacman -T checks the installed database without repository names.
			for (auto &Package : Packages)
			{
				if (Package.f_Find("/") >= 0)
				{
					o_Error = fg_Format("Arch package '{}' names a repository: declare the package name without it", Package);
					return {};
				}
			}

			return fInstall(gc_OSDependenciesPacmanScript);
		}

		if (fUsesManager("suse") || fUsesManager("opensuse") || fUsesManager("opensuse-leap") || fUsesManager("opensuse-tumbleweed") || fUsesManager("sles"))
			return fInstall(gc_OSDependenciesZypperScript);

		if (_Identity.m_ID == "macos")
			return fInstall(gc_OSDependenciesBrewScript);

		o_Error = fg_Format("No supported package manager for OS '{}'", _Identity.m_ID);
		return {};
	}
}

namespace NMib::NCloud::NAppManager
{
	// Hold the returned subscription while the install runs. An agent reports the install to the host before starting so the host can
	// account for it during stops and reboot checks.
	TCFuture<CActorSubscription> CAppManagerActor::fp_AdmitOSDependencyInstall()
	{
		if (mp_State.m_bStoppingApp || mp_bRebooting)
			co_return DMibErrorInstance("The AppManager is shutting down");

		if (mp_pEnvironmentAgent && !mp_pEnvironmentAgent->f_IsHostConnected())
			co_return DMibErrorInstance("Cannot request installation approval without a connection to the environment host");

		++mp_nOSDependencyInstalls;
		CActorSubscription Admission = g_ActorSubscription / [this]
			{
				--mp_nOSDependencyInstalls;
				if (mp_pEnvironmentAgent)
					mp_pEnvironmentAgent->f_ReportBusy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report the environment update state");
			}
		;

		// Report the end even if the start report timed out because the host may already have received the start.
		if (mp_pEnvironmentAgent)
		{
			auto ReportResult = co_await mp_pEnvironmentAgent->f_ReportBusy().f_Wrap();
			if (!ReportResult)
				co_return DMibErrorInstance("Could not obtain installation approval from the environment host. {}"_f << ReportResult.f_GetExceptionStr());

			// Recheck shutdown after host admission because the launcher receives its stop request later.
			if (mp_State.m_bStoppingApp)
				co_return DMibErrorInstance("The AppManager is shutting down");
		}

		co_return fg_Move(Admission);
	}

	TCFuture<void> CAppManagerActor::fp_EnsureOSDependencies(TCSharedPointer<CApplication> _pApplication)
	{
		if (_pApplication->m_Settings.m_OSDependencies.f_IsEmpty())
			co_return {};

		auto Result = co_await mp_OSDependencyInstaller
			(
				&COSDependencyInstallerActor::f_Install
				, fg_TempCopy(_pApplication->m_Settings.m_OSDependencies)
				, g_ActorFunctor / [this, _pApplication]() -> TCFuture<void>
				{
					if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
						fp_SetAppLaunchStatus(_pApplication, "Installing OS dependencies", CAppManagerInterface::EStatusSeverity_Warning);

					co_return {};
				}
			)
			.f_Wrap()
		;
		if (!Result)
			co_return DMibErrorInstance("Failed to install OS dependencies for '{}': {}"_f << _pApplication->m_Name << Result.f_GetExceptionStr());

		co_return {};
	}
}
