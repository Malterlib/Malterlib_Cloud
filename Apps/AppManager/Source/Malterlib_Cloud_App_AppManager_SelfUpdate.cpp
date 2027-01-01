// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Daemon/Daemon>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	static constexpr ch8 gc_SelfUpdateScript[] =
		{
#embed "Malterlib_Cloud_App_AppManager_SelfUpdate.sh"
			, '\0'
		}
	;

	TCFuture<bool> CAppManagerActor::fp_SelfUpdate(TCSharedPointer<CApplication> _pApplication)
	{
		if (CFile::fs_GetProgramDirectory() != mp_State.m_RootDirectory)
		{
			co_return DMibErrorInstance
				(
					"Cannot self update when root directory differs from program directory. '{}' != '{}'"_f << CFile::fs_GetProgramDirectory() << mp_State.m_RootDirectory
				)
			;
		}

		auto BlockingActorCheckout = fg_BlockingActor();

		TCAsyncResult<bool> UpdateResult = co_await
			(
				g_Dispatch(BlockingActorCheckout) /
				[
					SourceDir = _pApplication->f_GetDirectory()
					, AutoUpdateDelay = mp_AutoUpdateDelay
					, UpdateNotificationTimeout = mp_pUpdateNotifier->m_Timeout
					, ShutdownTimeoutOverride = mp_ShutdownTimeoutOverride
					, RelaunchDelay = mp_RelaunchDelay
				]
				() -> bool
				{
					CStr ProgramDir = CFile::fs_GetProgramDirectory();
					CStr ProgramPath = CFile::fs_GetProgramPath();

					CFile::CFindFilesOptions FindFilesOptions(SourceDir / "*", true);
					FindFilesOptions.m_AttribMask = EFileAttrib_File;
					FindFilesOptions.m_ExcludePatterns =
						{
							SourceDir / "TempVersion"
							, SourceDir / "TempVersionDownload"
							, SourceDir / mcp_pArchiveUnpackDirectory
							, SourceDir / ".tmp"
							, SourceDir / ".home"
							, SourceDir / mcp_pEnvironmentStorageDirectory
							, SourceDir / mcp_pVMImagesDirectory
							, SourceDir / "*" / mcp_pEnvironmentStorageDirectory
							, SourceDir / "*" / mcp_pVMImagesDirectory
						}
					;

					auto Files = CFile::fs_FindFiles(FindFilesOptions);

					bool bUpdatedFiles = false;
					for (auto &File : Files)
					{
						CStr RelativePath = File.m_Path.f_Extract(SourceDir.f_GetLen() + 1);
						CStr Source = CFile::fs_AppendPath(ProgramDir, RelativePath);
						if (CFile::fs_DiffCopyFileOrDirectory(File.m_Path, CFile::fs_AppendPath(ProgramDir, RelativePath), nullptr, {}, 0.0))
							bUpdatedFiles = true;
					}

					if (!bUpdatedFiles)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "No changes found when running self update");
						return false;
					}

					CStr Script = gc_SelfUpdateScript;

					CStr FileName = fg_Format("{}/TempScripts/Bash_{}.sh", ProgramDir, CHash_MD5::fs_DigestFromData(Script.f_GetStr(), Script.f_GetLen()).f_GetString());
					if (!CFile::fs_FileExists(FileName))
					{
						CFile::fs_CreateDirectory(CFile::fs_GetPath(FileName));
						CFile::fs_WriteStringToFile(FileName, Script, false, EFileAttrib_UnixAttributesValid | EFileAttrib_UserExecute | EFileAttrib_UserRead | EFileAttrib_UserWrite);
					}

					CProcessLaunchParams Params;
					Params.m_bAllowExecutableLocate = true;
					Params.m_WorkingDirectory = ProgramDir;
					Params.m_bMergeEnvironment = true;
					Params.m_Environment["AppManagerPID"] = "{}"_f << NProcess::NPlatform::fg_Process_GetCurrentUID();

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Running self update script");

					NContainer::TCVector<CStr> CommandLine;
					NSys::fg_Process_GetCommandLineArgs(CommandLine);

					bool bDaemon = false;
					bool bDaemonDebug = false;
					bool bDaemonStandalone = false;
					bool bDaemonSupportRestart = CDaemon::fs_SupportsAutoRestart();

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
						DError("Program not running as daemon or in daemon debug mode, so self update is not supported");

					TCVector<CStr> ExtraLaunchParams;

					if (AutoUpdateDelay != mc_DefaultAutoUpdateDelay && (bDaemonDebug || bDaemonStandalone))
						ExtraLaunchParams.f_Insert("--auto-update-delay={}"_f << AutoUpdateDelay);

					// Pass the testing and debugging timeouts only in standalone or daemon debug mode. A service restart uses its service
					// configuration and can launch an older build that lacks these options.
					if (UpdateNotificationTimeout != mc_DefaultUpdateNotificationTimeout && (bDaemonDebug || bDaemonStandalone))
						ExtraLaunchParams.f_Insert("--update-notification-timeout={}"_f << UpdateNotificationTimeout);

					if (ShutdownTimeoutOverride && (bDaemonDebug || bDaemonStandalone))
						ExtraLaunchParams.f_Insert("--shutdown-timeout={}"_f << *ShutdownTimeoutOverride);

					if (RelaunchDelay != mc_DefaultRelaunchDelay && (bDaemonDebug || bDaemonStandalone))
						ExtraLaunchParams.f_Insert("--relaunch-delay={}"_f << RelaunchDelay);

					if (!ExtraLaunchParams.f_IsEmpty())
						Params.m_Environment["ExtraLaunchParams"] = CProcessLaunchParams::fs_GetParamsBash(ExtraLaunchParams);

					CStr StdOut;
					CStr StdErr;
					uint32 ExitCode;
					if (bDaemon && bDaemonSupportRestart)
					{
						CDaemon::fs_QuitDaemon(); // Initiate application quit
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Self updating by quitting daemon");
					}
					else if (CProcessLaunch::fs_LaunchBlock(CProcessLaunch::fs_GetBashPath(), fg_CreateVector(FileName, ProgramPath, Type), StdOut, StdErr, ExitCode, Params))
					{
						if (ExitCode)
							DMibError(fg_Format("Self update script failed with exit code {} and reported: {}", ExitCode, fg_ConcatOutput(StdOut, StdErr)));
						else if (bDaemonDebug || bDaemonStandalone)
							CDaemon::fs_QuitDaemon(); // Initiate application quit
					}
					else
						DMibError(fg_Format("Failed to launch self update script: {}", StdErr));

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Self update restart was initiated successfully {}", fg_ConcatOutput(StdOut, StdErr));

					return true;
				}
			)
			.f_Wrap()
		;

		if (!UpdateResult)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Self update failed: {}", UpdateResult.f_GetExceptionStr());

		co_return fg_Move(UpdateResult);
	}
}
