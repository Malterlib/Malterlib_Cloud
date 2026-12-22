// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/Daemon/Daemon>

namespace NMib::NCloud::NAppManager
{
#ifdef DPlatformFamily_Linux
	static constexpr ch8 const gc_RebootScript[] =
		{
#	embed "Malterlib_Cloud_App_AppManager_Reboot.sh"
			, '\0'
		}
	;
#endif

	bool CAppManagerActor::fp_RebootRefusesGuestWork() const
	{
		return mp_bRebooting || mp_nRebootsPastDeadline;
	}

	bool CAppManagerActor::fp_RebootRefusesUpdate(CApplication const &_Application) const
	{
		return mp_bRebooting || (mp_nRebootsPastDeadline && !_Application.m_Settings.m_LaunchEnvironment.f_IsEmpty());
	}

	auto CAppManagerActor::fp_Reboot(bool _bErrorOnPreventReboot) -> TCFuture<ERebootResult>
	{
#ifndef DPlatformFamily_Linux
		co_return ERebootResult::mc_NotSupported;
#else
		CStopwatch Stopwatch{true};

		// Each request ends only its own refusal, since a request that fails can overlap one that still waits
		TCSharedPointer<bool> pPastDeadline = fg_Construct(false);
		auto EndRefusal = g_OnScopeExitActor / [this, pPastDeadline]
			{
				if (*pPastDeadline)
					--mp_nRebootsPastDeadline;

				if (!fp_RebootRefusesGuestWork() && mp_bPendingAutoUpdate)
					fp_AutoUpdate_Update(false);
			}
		;

		fp64 HostPreventedSeconds = 0.0;
		while (true)
		{
			if (mp_bRebooting)
				co_return ERebootResult::mc_AlreadyScheduled;

			if (HostPreventedSeconds > 10_minutes)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Critical, "Aborted reboot due to timeout. Reboot has to be scheduled manually.");
				co_return ERebootResult::mc_AlreadyScheduled;
			}

			bool bIgnoreGuestDeferrals = Stopwatch.f_GetTime() >= CAppManagerGuestDeferral::mc_LimitSeconds;
			if (bIgnoreGuestDeferrals && !fg_Exchange(*pPastDeadline, true))
				++mp_nRebootsPastDeadline;

			CStopwatch IterationStopwatch{true};
			auto Prevented = co_await mp_pRebootPrevention->f_CheckAndLog
				(
					{
						.m_bErrorOnPreventReboot = _bErrorOnPreventReboot
						, .m_bCriticalLog = Stopwatch.f_GetTime() > 5_minutes
						, .m_bIgnoreGuestDeferrals = bIgnoreGuestDeferrals
					}
				)
			;

			if (Prevented == CRebootPreventionTracker::EPreventedReboot::mc_None)
				break;

			co_await fg_Timeout(10.0);

			if (Prevented == CRebootPreventionTracker::EPreventedReboot::mc_Host)
				HostPreventedSeconds += IterationStopwatch.f_GetTime();
		}

		if (mp_bRebooting)
			co_return ERebootResult::mc_AlreadyScheduled;

		// Check after waiting for reboot prevention. Once AppManager dispatches the reboot command, shutdown cannot cancel it.
		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		mp_bRebooting = true;

		auto BlockingActorCheckout = fg_BlockingActor();

		auto Result = co_await
			(
				g_Dispatch(BlockingActorCheckout) / []()
				{
					CStr ProgramDir = CFile::fs_GetProgramDirectory();
					CStr ProgramPath = CFile::fs_GetProgramPath();

					CProcessLaunchParams Params;
					Params.m_bAllowExecutableLocate = true;
					Params.m_WorkingDirectory = ProgramDir;
					Params.m_bMergeEnvironment = true;
					Params.m_bCreateNewProcessGroup = true;
					Params.m_Environment["AppManagerPID"] = "{}"_f << NProcess::NPlatform::fg_Process_GetCurrentUID();

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Running reboot script");

					NContainer::TCVector<CStr> CommandLine;
					NSys::fg_Process_GetCommandLineArgs(CommandLine);

					bool bDaemon = false;
					bool bDaemonDebug = false;
					bool bDaemonStandalone = false;

					for (auto &Parameter : CommandLine)
					{
						if (Parameter == "--daemon-run" || Parameter == "-Service")
							bDaemon = true;
						else if (Parameter == "--daemon-run-debug")
							bDaemonDebug = true;
						else if (Parameter == "--daemon-run-standalone")
							bDaemonStandalone = true;
					}

					CStr Type;
					if (bDaemonDebug)
						Type = "DaemonDebug";
					else if (bDaemonStandalone)
						Type = "DaemonStandalone";
					else if (bDaemon)
						Type = "Daemon";
					else
						DError("Program not running as daemon or in daemon debug mode, so reboot is not supported");

					CStr Script = gc_RebootScript;

					CStr FileName = fg_Format("{}/TempScripts/Bash_{}.sh", ProgramDir, CHash_MD5::fs_DigestFromData(Script.f_GetStr(), Script.f_GetLen()).f_GetString());
					if (!CFile::fs_FileExists(FileName))
					{
						CFile::fs_CreateDirectory(CFile::fs_GetPath(FileName));
						CFile::fs_WriteStringToFile(FileName, Script, false, EFileAttrib_UnixAttributesValid | EFileAttrib_UserExecute | EFileAttrib_UserRead | EFileAttrib_UserWrite);
					}

					CStr StdOut;
					CStr StdErr;
					uint32 ExitCode;

					if (CProcessLaunch::fs_LaunchBlock(CProcessLaunch::fs_GetBashPath(), fg_CreateVector(FileName, ProgramPath, Type), StdOut, StdErr, ExitCode, Params))
					{
						if (ExitCode)
							DMibError(fg_Format("Reboot script failed with exit code {} and reported: {}", ExitCode, fg_ConcatOutput(StdOut, StdErr)));
						else if (bDaemonDebug || bDaemonStandalone)
							CDaemon::fs_QuitDaemon(); // Initiate application quit
					}
					else
						DMibError(fg_Format("Failed to launch reboot script: {}", StdErr));

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Reboot was initiated successfully {}", fg_ConcatOutput(StdOut, StdErr));
				}
			)
			.f_Wrap()
		;

		if (!Result)
		{
			mp_bRebooting = false;
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Reboot failed: {}", Result.f_GetExceptionStr());
			co_return Result.f_GetException();
		}

		// The script stops AppManager after it returned, so a failure there is only noticed by still running
		fg_OneshotTimer
			(
				10_minutes
				, [this]() -> TCFuture<void>
				{
					if (mp_State.m_bStoppingApp)
						co_return {};

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Critical, "The reboot script did not stop AppManager. Reboot has to be scheduled manually.");

					mp_bRebooting = false;
					if (!fp_RebootRefusesGuestWork() && mp_bPendingAutoUpdate)
						fp_AutoUpdate_Update(false);

					co_return {};
				}
			)
		;

		co_return ERebootResult::mc_Scheduled;
#endif
	}
}
