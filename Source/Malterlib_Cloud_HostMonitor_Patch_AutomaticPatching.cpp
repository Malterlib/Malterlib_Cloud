// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_HostMonitor.h"
#include "Malterlib_Cloud_HostMonitor_Internal.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Process/ProcessLaunchActor>

namespace NMib::NCloud
{
	using namespace NProcess;

#ifdef DPlatformFamily_Linux
	namespace
	{
		constexpr ch8 const gc_DpkgRecoveryNeededScript[] =
			{
#	embed "Scripts/HostMonitor_DpkgRecoveryNeeded.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_RepairDpkgScript[] =
			{
#	embed "Scripts/HostMonitor_RepairDpkg.sh"
				, '\0'
			}
		;
	}
#endif

	// The package manager runs in a process group of its own, so that the end of the patching terminates the processes it starts with it, like
	// dpkg and its maintainer scripts.
	TCFuture<void> CHostMonitor::CInternal::f_RunApt(CStr _Application, TCVector<CStr> _Params)
	{
		if (m_bPatchingEnded)
			co_return DMibErrorInstance("Host monitor patching has stopped");

		TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
		auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

		uint64 iLaunch = ++m_iPackageManagerLaunch;
		m_PackageManagerLaunches[iLaunch] = LaunchActor;
		auto RemoveLaunch = g_OnScopeExit / [this, iLaunch]
			{
				m_PackageManagerLaunches.f_Remove(iLaunch);
			}
		;

		CProcessLaunchActor::CSimpleLaunch Launch
			{
				_Application
				, _Params
				, CFile::fs_GetProgramDirectory()
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			}
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error | CProcessLaunchActor::ELogFlag_StdOut | CProcessLaunchActor::ELogFlag_StdErr;
		Launch.m_Params.m_Environment["DEBIAN_FRONTEND"] = "noninteractive";
		Launch.m_Params.m_Environment["NEEDRESTART_MODE"] = "l";
		Launch.m_Params.m_bCreateNewProcessGroup = true;

		co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch));

		co_return {};
	}

	// Probe dpkg separately from apt-check. An interrupted install can leave packages unconfigured after all available versions have been unpacked.
	TCFuture<bool> CHostMonitor::CInternal::f_Patch_DpkgRecoveryNeeded()
	{
#ifndef DPlatformFamily_Linux
		co_return false;
#else
		TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
		auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

		CProcessLaunchActor::CSimpleLaunch Launch
			{
				"/bin/sh"
				, {"-c", gc_DpkgRecoveryNeededScript}
				, CFile::fs_GetProgramDirectory()
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			}
		;
		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error;

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch)).f_Wrap();
		if (!Result)
		{
			DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Failed to check for an interrupted dpkg run: {}", Result.f_GetExceptionStr());
			co_return false;
		}

		co_return !Result->f_GetStdOut().f_Trim().f_IsEmpty();
#endif
	}

	TCFuture<void> CHostMonitor::CInternal::f_Patch_RepairDpkg()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		co_await f_RunApt("/bin/sh", {"-c", gc_RepairDpkgScript});

		co_return {};
#endif
	}

	TCFuture<void> CHostMonitor::CInternal::f_Patch_InstallPatches()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		co_await f_Patch_RepairDpkg();

		co_await f_RunApt("apt-get", {"update"});

		// Recheck admission after repair and index refresh. Shutdown can begin during either operation.
		if (m_Config.m_fCheckPatchingAdmitted)
		{
			auto CheckResult = co_await m_Config.m_fCheckPatchingAdmitted().f_Wrap();
			if (!CheckResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped the automatic package upgrade. {}", CheckResult.f_GetExceptionStr());
				co_return {};
			}
		}

		// apt-get --yes leaves dpkg's configuration file prompts unanswered. Use dpkg's default action and keep the local file when there is no default.
		co_await f_RunApt("apt-get", {"-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold", "dist-upgrade", "--yes"});

		// The shutdown can also begin while the upgrade runs. Removing packages is a separate change from the upgrade that finished.
		if (m_Config.m_fCheckPatchingAdmitted)
		{
			auto CheckResult = co_await m_Config.m_fCheckPatchingAdmitted().f_Wrap();
			if (!CheckResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped automatic removal of unused packages. {}", CheckResult.f_GetExceptionStr());
				co_return {};
			}
		}

		co_await f_RunApt("apt-get", {"autoremove", "--yes"});

		co_return {};
#endif
	}
}
