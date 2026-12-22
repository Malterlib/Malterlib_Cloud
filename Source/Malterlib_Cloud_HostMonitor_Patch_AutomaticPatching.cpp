// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_HostMonitor.h"
#include "Malterlib_Cloud_HostMonitor_Internal.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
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

	// Use a separate process group so cancellation or timeout can stop the package manager and its child processes.
	// Return stdout on success. If the timeout expires, request process-tree termination and report the timeout when the launch returns.
	TCFuture<CStr> CHostMonitor::CInternal::f_RunApt(CStr _Application, TCVector<CStr> _Params, fp64 _Timeout)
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

		TCSharedPointer<bool> pTimedOut = fg_Construct(false);
		CActorSubscription Deadline;
		if (_Timeout > 0.0)
		{
			Deadline = co_await fg_OneshotTimerAbortable
				(
					_Timeout
					, [LaunchActor, pTimedOut]() -> TCFuture<void>
					{
						*pTimedOut = true;
						co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
							> fg_LogWarning("Malterlib/Cloud/HostMonitor", "Failed to terminate the timed-out package manager")
						;

						co_return {};
					}
				)
			;
		}

		// Recheck cancellation after registering the timer. The stop may already have visited active processes before this process
		// launched.
		if (m_bPatchingEnded)
			co_return DMibErrorInstance("Host monitor patching has stopped");

		auto Result = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch)).f_Wrap();
		if (*pTimedOut)
			co_return DMibErrorInstance("'{}' timed out after {} seconds"_f << _Application << _Timeout);

		if (!Result)
			co_return Result.f_GetException();

		co_return Result->f_GetStdOut();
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
		auto RepairResult = co_await f_RunApt("/bin/sh", {"-c", gc_RepairDpkgScript}).f_Wrap();

		if (m_Config.m_bKernelManagedExternally && (!RepairResult || RepairResult->f_Find("MalterlibDpkgRepairHadWork") >= 0))
			m_bPatchesInstalledWithExternalKernel = true;

		if (!RepairResult)
			co_return RepairResult.f_GetException();

		co_return {};
#endif
	}

	TCFuture<void> CHostMonitor::CInternal::f_Patch_InstallPatches()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		if (m_Config.m_bRepairPackageManager)
			co_await f_Patch_RepairDpkg();

		co_await f_RunApt("apt-get", {"update"}, mc_IndexRefreshTimeout);

		// Recheck admission after repair and index refresh. A newer configuration or shutdown can arrive during either operation.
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

		// A successful container upgrade can replace libraries that needrestart does not associate with a service or login session. Mark a
		// restart before cleaning up packages so a cleanup failure does not hide the upgrade.
		if (m_Config.m_bKernelManagedExternally)
			m_bPatchesInstalledWithExternalKernel = true;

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
