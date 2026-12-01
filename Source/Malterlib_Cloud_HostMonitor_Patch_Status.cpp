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

	TCFuture<bool> CHostMonitor::CInternal::f_Patch_RebootNeeded()
	{
#ifndef DPlatformFamily_Linux
		co_return false;
#else
		static constexpr CStr c_NeedRestartExecutable = gc_Str<"/usr/sbin/needrestart">;

		auto BlockingActorCheckout = fg_BlockingActor();
		auto [bHasCheckNeedRestart, bReebootRequired] = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [=]() -> TCFuture<TCTuple<bool, bool>>
				{
					auto CaptureExceptions = co_await (g_CaptureExceptions.f_Specific<NFile::CExceptionFile>() % "Failed to read the patch status from file");

					static constexpr CStr c_RebootRequiredFile = gc_Str<"/var/run/reboot-required">;

					co_return
						{
							CFile::fs_FileExists(c_NeedRestartExecutable)
							, CFile::fs_FileExists(c_RebootRequiredFile) && !CFile::fs_ReadStringFromFile(c_RebootRequiredFile, true).f_Trim().f_IsEmpty()
						}
					;
				}
			)
		;

		if (bHasCheckNeedRestart)
		{
			TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
			auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

			TCVector<CStr> Arguments = {"-p"};

			// The kernel check reports UNKN when the kernel is managed outside this OS installation.
			if (m_Config.m_bKernelManagedExternally)
				Arguments.f_InsertLast("-l");

			CProcessLaunchActor::CSimpleLaunch Launch
				{
					c_NeedRestartExecutable
					, Arguments
					, CFile::fs_GetPath(c_NeedRestartExecutable)
					, CProcessLaunchActor::ESimpleLaunchFlag_None
				}
			;

			Launch.m_ToLog = CProcessLaunchActor::ELogFlag_None;

			auto LaunchResult = co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch));

			auto Output = LaunchResult.f_GetStdOut();

			if (LaunchResult.m_ExitCode == 0 && Output.f_StartsWith("OK "))
				co_return bReebootRequired;
			else if (LaunchResult.m_ExitCode == 1 && Output.f_StartsWith("WARN "))
				co_return true; // Services etc needs restarting, just reboot instead
			else if (LaunchResult.m_ExitCode == 2 && Output.f_StartsWith("CRIT "))
				co_return true; // Kernel updates needs restart
			else if (LaunchResult.m_ExitCode == 3 && Output.f_StartsWith("UNKN "))
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "needrestart couldn't determine if reboot is needed: {}", LaunchResult.f_GetCombinedOut());
			else
				DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "needrestart check failed: {}", LaunchResult.f_GetCombinedOut());
		}

		co_return bReebootRequired;
#endif
	}

#ifdef DPlatformFamily_Linux
	static constexpr CStr gc_AptCheckExecutable = gc_Str<"/usr/lib/update-notifier/apt-check">;
#endif

	auto CHostMonitor::CInternal::f_Patch_PatchesNeeded(bool _bRefreshPackageIndexes) -> TCFuture<CPatchesNeeded>
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		bool bAptCheckExists = false;

		{
			auto BlockingActorCheckout = fg_BlockingActor();
			bAptCheckExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [] -> bool
					{
						return CFile::fs_FileExists(gc_AptCheckExecutable);
					}
				)
			;
		}

		CPatchesNeeded PatchesNeeded;

		// A missing apt-check leaves the pending count unknown when the caller requests an index refresh or requires a patch check.
		if (!bAptCheckExists && (_bRefreshPackageIndexes || m_Config.m_bPatchCheckRequired))
			PatchesNeeded.m_Unavailable = "{} is not installed"_f << gc_AptCheckExecutable;

		if (bAptCheckExists)
		{
			if (_bRefreshPackageIndexes)
			{
				// A concurrent package manager can hold the package list lock, causing refresh to fail.
				CActorSubscription Turn;
				if (m_Config.m_fPackageManagerTurn)
				{
					auto TurnResult = co_await m_Config.m_fPackageManagerTurn().f_Wrap();
					if (TurnResult)
						Turn = fg_Move(*TurnResult);
					else
						DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Error, "Failed to wait for the package manager: {}", TurnResult.f_GetExceptionStr());
				}

				// Use strict error mode because a repository refresh can otherwise warn and leave stale or missing indexes.
				auto RefreshResult = co_await f_RunApt("apt-get", {"-o", "APT::Update::Error-Mode=any", "update"}).f_Wrap();

				if (Turn)
					co_await fg_Exchange(Turn, nullptr)->f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/HostMonitor", "Failed to end the turn of the package manager");

				// A failed refresh can leave stale or missing lists, so report pending patches as unknown.
				if (!RefreshResult)
				{
					PatchesNeeded.m_Unavailable = "Failed to refresh the package indexes: {}"_f << RefreshResult.f_GetExceptionStr();
					co_return fg_Move(PatchesNeeded);
				}
			}

			TCActor<CProcessLaunchActor> LaunchActor(fg_Construct());
			auto AutoDestroy = co_await fg_AsyncDestroy(LaunchActor);

			CProcessLaunchActor::CSimpleLaunch Launch
				{
					gc_AptCheckExecutable
					, {}
					, CFile::fs_GetPath(gc_AptCheckExecutable)
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				}
			;

			Launch.m_ToLog = CProcessLaunchActor::ELogFlag_Error;

			auto PatchesNeededStrings = (co_await LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch))).f_GetStdErr().f_Trim().f_Split<true>(";");

			// The apt-check total includes security patches. When normal updates trigger an upgrade, it includes pending security patches even
			// if the security flag is off.
			if (PatchesNeededStrings.f_GetLen() >= 1)
				PatchesNeeded.m_nNormalPatches = PatchesNeededStrings[0].f_ToInt(uint32(0));

			if (PatchesNeededStrings.f_GetLen() >= 2)
				PatchesNeeded.m_nSecurityPatches = PatchesNeededStrings[1].f_ToInt(uint32(0));
		}

		co_return PatchesNeeded;
#endif
	}

	TCFuture<bool> CHostMonitor::CInternal::f_PeriodicUpdate_Patch_PatchStatus()
	{
#ifndef DPlatformFamily_Linux
		co_return {};
#else
		auto OnResume = co_await m_pThis->f_CheckDestroyedOnResume();

		CLogError LogError("Malterlib/Cloud/HostMonitor");

		// Reboot detection uses local state and can run even when pending patch counts are unknown.
		auto fPatchesNeeded = [](TCAsyncResult<CPatchesNeeded> &&_Result) -> CPatchesNeeded
			{
				if (_Result)
					return fg_Move(*_Result);

				CPatchesNeeded PatchesNeeded;
				PatchesNeeded.m_Unavailable = _Result.f_GetExceptionStr();
				return PatchesNeeded;
			}
		;

		// An interrupted dpkg is repaired also when the automatic update settings don't call for an upgrade, which then doesn't run.
		bool bDpkgRecoveryNeeded = m_Config.m_bRepairPackageManager && co_await f_Patch_DpkgRecoveryNeeded();

		auto PatchesNeeded = fPatchesNeeded(co_await f_Patch_PatchesNeeded(m_Config.m_bRefreshPackageIndexes).f_Wrap());

		// Patch flags decide whether an upgrade starts. The actual dist-upgrade includes all packages.
		auto fUpgradeCalledFor = [&](CPatchesNeeded const &_PatchesNeeded)
			{
				return (_PatchesNeeded.m_nSecurityPatches && fg_IsSet(m_Config.m_AutomaticUpdateFlags, EAutomaticUpdatesFlag::mc_SecurityUpdates))
					|| (_PatchesNeeded.m_nNormalPatches && fg_IsSet(m_Config.m_AutomaticUpdateFlags, EAutomaticUpdatesFlag::mc_NormalUpdates))
				;
			}
		;

		bool bUpgrade = fUpgradeCalledFor(PatchesNeeded);

		// A repair alone reads the counts again, which a failed refresh can have left unknown, so an upgrade that those counts call for runs in
		// a second pass instead of at the next check. The second pass upgrades, which ends the loop.
		while (bUpgrade || bDpkgRecoveryNeeded)
		{
			if (m_Config.m_fOnPatchingChanged)
			{
				auto StartResult = co_await m_Config.m_fOnPatchingChanged(true).f_Wrap();
				if (!StartResult)
				{
					DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped installing patches automatically: {}", StartResult.f_GetExceptionStr());
					break;
				}
			}

			// The check before the package manager turn can see the update journal of an OS dependency installation that held the turn,
			// which dpkg writes during ordinary changes, and can miss a dpkg run that was interrupted after it, which the upgrade repairs.
			// So the repair follows the check under the turn. The repair decides on the restart after it.
			bDpkgRecoveryNeeded = m_Config.m_bRepairPackageManager && co_await f_Patch_DpkgRecoveryNeeded();

			// The settings can be superseded while the probe runs, and settings that a newer configuration superseded don't change packages
			bool bStillAdmitted = true;
			if ((bUpgrade || bDpkgRecoveryNeeded) && m_Config.m_fCheckPatchingAdmitted)
			{
				auto CheckResult = co_await m_Config.m_fCheckPatchingAdmitted().f_Wrap();
				if (!CheckResult)
				{
					DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Warning, "Skipped installing patches automatically: {}", CheckResult.f_GetExceptionStr());
					bStillAdmitted = false;
				}
			}

			// A repair or upgrade that a reboot or shutdown interrupts leaves dpkg interrupted, which the next check repairs, so neither a
			// reboot that an administrator forces nor an automatic or scheduled reboot waits for it
			if (bStillAdmitted && (bUpgrade || bDpkgRecoveryNeeded))
			{
				auto InstallResult = co_await (bUpgrade ? f_Patch_InstallPatches() : f_Patch_RepairDpkg()).f_Wrap();
				if (!InstallResult)
					DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Error, "Failed to install patches automatically (OS patch status): {}", InstallResult.f_GetExceptionStr());
			}

			if (m_Config.m_fOnPatchingChanged)
				co_await m_Config.m_fOnPatchingChanged(false).f_Wrap() > LogError("Failed to report patching end (OS patch status)");

			if (m_bPatchingEnded)
				co_return DMibErrorInstance("The patching of the host monitor has ended");

			// The repair alone doesn't refresh the indexes in the strict mode of the patch check, so counts that a failed refresh left unknown
			// are read after another refresh.
			bool bRefreshAgain = !bUpgrade && !PatchesNeeded.m_Unavailable.f_IsEmpty() && m_Config.m_bRefreshPackageIndexes;
			PatchesNeeded = fPatchesNeeded(co_await f_Patch_PatchesNeeded(bRefreshAgain).f_Wrap());

			if (bUpgrade || !bStillAdmitted)
				break;

			bUpgrade = fUpgradeCalledFor(PatchesNeeded);
			if (!bUpgrade)
				break;
		}

		// A repair that failed or didn't run, like one that a package manager run of an administrator held off, leaves the installation
		// interrupted, which the sensor reports.
		if (bDpkgRecoveryNeeded)
			bDpkgRecoveryNeeded = co_await f_Patch_DpkgRecoveryNeeded();

		bool bRebootRequired = co_await f_Patch_RebootNeeded() || m_bPatchesInstalledWithExternalKernel;

		// Preserve the original security patch age when counts become unknown. Otherwise clear it when the returned security patch count is
		// zero, including the default count when optional apt-check is missing.
		bool bSecurityPatchesNeeded = PatchesNeeded.m_Unavailable.f_IsEmpty() ? PatchesNeeded.m_nSecurityPatches > 0 : m_PatchDatabaseState.m_ProblemStart_SecurityPatches.f_IsValid();

		if (!m_OsPatchStatusReporter)
		{
			CDistributedAppSensorReporter::CSensorInfo SensorInfo;
			SensorInfo.m_Identifier = "org.malterlib.os.patch.status";
			SensorInfo.m_Name = "OS Patch Status";
			SensorInfo.m_Type = CDistributedAppSensorReporter::ESensorDataType_Status;
			SensorInfo.m_Metadata = m_SensorMetadata;
			if (m_Config.m_PatchInterval != 0.0)
				SensorInfo.m_ExpectedReportInterval = m_Config.m_PatchInterval;

			m_OsPatchStatusReporter = co_await m_SensorStore(&CDistributedAppSensorStoreLocal::f_OpenSensorReporter, fg_Move(SensorInfo));
		}

		bool bUpdateDatabase = false;

		CCloudManager::CVersion CloudManagerVersion;
		CloudManagerVersion.m_Major = m_CurrentOsVersion.m_Major;
		CloudManagerVersion.m_Minor = m_CurrentOsVersion.m_Minor;
		CloudManagerVersion.m_Revision = m_CurrentOsVersion.m_Revision;

		CDistributedAppSensorReporter::CStatus Status;
		Status.m_Severity = CDistributedAppSensorReporter::EStatusSeverity_Ok;

		auto fSetProblemStatus = [&](bool _bIsProblem, CStr const &_Description, CTime &o_ProblemStartTime, fp64 const &_ReportWarningAfter, fp64 const &_ReportErrorAfter)
			{
				if (!_bIsProblem)
				{
					if (o_ProblemStartTime.f_IsValid())
					{
						bUpdateDatabase = true;
						o_ProblemStartTime = CTime();
					}

					return;
				}

				if (!o_ProblemStartTime.f_IsValid())
				{
					bUpdateDatabase = true;
					o_ProblemStartTime = CTime::fs_NowUTC();
				}

				auto TimeInProblem = (CTime::fs_NowUTC() - o_ProblemStartTime).f_GetSecondsFraction();

				if (TimeInProblem >= _ReportErrorAfter)
					Status.m_Severity = fg_Max(Status.m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Error);
				else if (TimeInProblem >= _ReportWarningAfter)
					Status.m_Severity = fg_Max(Status.m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Warning);
				else
					Status.m_Severity = fg_Max(Status.m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Info);

				fg_AddStrSep(Status.m_Description, "{} {}"_f << _Description << fg_SecondsDurationToHumanReadable(TimeInProblem), "\n");
			}
		;

		fSetProblemStatus
			(
				bRebootRequired
				, "Reboot has been required for"
				, m_PatchDatabaseState.m_ProblemStart_RebootRequired
				, m_Config.m_ReportWarningAfter_RebootRequired
				, m_Config.m_ReportErrorAfter_RebootRequired
			)
		;

		fSetProblemStatus
			(
				bSecurityPatchesNeeded
				, "Security patches have needed to be installed for"
				, m_PatchDatabaseState.m_ProblemStart_SecurityPatches
				, m_Config.m_ReportWarningAfter_SecurityPatch
				, m_Config.m_ReportErrorAfter_SecurityPatch
			)
		;

		if (!PatchesNeeded.m_Unavailable.f_IsEmpty())
		{
			Status.m_Severity = fg_Max(Status.m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Warning);
			fg_AddStrSep(Status.m_Description, "Pending patches unknown: {}"_f << PatchesNeeded.m_Unavailable, "\n");
		}

		if (bDpkgRecoveryNeeded)
		{
			Status.m_Severity = fg_Max(Status.m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Warning);
			fg_AddStrSep(Status.m_Description, "An interrupted package installation isn't repaired", "\n");
		}

		if (PatchesNeeded.m_nNormalPatches)
			fg_AddStrSep(Status.m_Description, "{} normal patches available to be installed"_f << PatchesNeeded.m_nNormalPatches, "\n");

		if (PatchesNeeded.m_nSecurityPatches)
			fg_AddStrSep(Status.m_Description, "{} security patches available to be installed"_f << PatchesNeeded.m_nSecurityPatches, "\n");

		if (Status.m_Description.f_IsEmpty())
			Status.m_Description = "Patches up to date";

		CDistributedAppSensorReporter::CSensorReading Reading;
		Reading.m_Data = fg_Move(Status);

		co_await m_OsPatchStatusReporter->m_fReportReadings(TCVector<CDistributedAppSensorReporter::CSensorReading>{fg_Move(Reading)}).f_Wrap()
			> LogError("Failed to report readings (OS patch status)")
		;

		if (bRebootRequired && fg_IsSet(m_Config.m_AutomaticUpdateFlags, EAutomaticUpdatesFlag::mc_AutomaticReboot))
		{
			if (m_Config.m_fOnRebootNeeded)
				m_Config.m_fOnRebootNeeded() > LogError("Failed to initiate automatic reboot (OS patch status)");
		}

		co_return bUpdateDatabase;
#endif
	}
}
