// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/LogError>
#include <Mib/Concurrency/ActorSubscription>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::fp_StartPendingSelfUpdateReporting(CPendingSelfupdate const &_Pending)
	{
		auto *pApplication = mp_Applications.f_FindEqual(_Pending.m_Name);
		if (!pApplication)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Could not find pending self update application: {}", _Pending.m_Name);
			return;
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Starting pending self update reporting");

		mp_bPendingSelfUpdateInProgress = true;
		auto CleanupAutoUpdate = g_OnScopeExitActor / [this]
			{
				mp_bPendingSelfUpdateInProgress = false;
				fp_AutoUpdate_Update();
			}
		;

		TCSharedPointer<NTime::CStopwatch> pStopwatch = fg_Construct(true);

		pStopwatch->f_AddOffset((_Pending.m_StartUpdateTime - CTime::fs_NowUTC()).f_GetSecondsFraction());

		TCSharedPointerSupportWeak<CUpdateApplicationState> pUpdateState = fg_Construct();
		pUpdateState->m_pApplication = *pApplication;
		pUpdateState->m_UniqueUpdateID = _Pending.m_UniqueUpdateID;
		pUpdateState->m_pStopwatch = pStopwatch;
		pUpdateState->m_StartUpdateTime = _Pending.m_StartUpdateTime;
		pUpdateState->m_VersionID = _Pending.m_VersionID;
		pUpdateState->m_VersionTime = _Pending.m_VersionTime;
		pUpdateState->m_VersionRetrySequence = _Pending.m_VersionRetrySequence;
		pUpdateState->m_bPendingSelfUpdate = true;

		auto &Application = **pApplication;

		// An older AppManager can record the retry sequence it selected before download. The downloaded build can carry a higher sequence.
		if
		(
			Application.m_LastInstalledVersion == _Pending.m_VersionID
			&& Application.m_LastInstalledVersionInfo.m_Time == _Pending.m_VersionTime
			&& Application.m_LastTriedInstalledVersion == _Pending.m_VersionID
			&& Application.m_LastTriedInstalledVersionInfo.m_Time == _Pending.m_VersionTime
			&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == Application.m_LastInstalledVersionInfo.m_RetrySequence
		)
		{
			pUpdateState->m_VersionRetrySequence = Application.m_LastInstalledVersionInfo.m_RetrySequence;
		}

		// Legacy records without a build can leave an earlier attempt marked as last tried. A failed self-update must record its own
		// attempt in that case.
		pUpdateState->m_bSetLastTried
			= !_Pending.m_bVersionFromInstalled
			||
			(
				Application.m_LastTriedInstalledVersion == _Pending.m_VersionID
				&& Application.m_LastTriedInstalledVersionInfo.m_Time == _Pending.m_VersionTime
				&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == _Pending.m_VersionRetrySequence
			)
		;

		pUpdateState->m_fOnInfo = [Name = (*pApplication)->m_Name](CStr const &_Info)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pending self update '{}': {}", Name, _Info);
			}
		;

		mp_pPendingSelfUpdate = pUpdateState.f_Weak();

		// Keep automatic updates blocked until startup finishes recording the self-update result.
		auto fOnRecorded = [CleanupAutoUpdate](TCAsyncResult<void> &&_Result)
			{
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to record the result of the pending self-update. {}", _Result.f_GetExceptionStr());
			}
		;

		fg_Move(mp_InitialStartupResultFuture) > [this, pUpdateState, fOnRecorded](TCAsyncResult<void> &&_Result)
			{
				// If shutdown interrupts startup, leave the installed build unfinished. Startup already consumed the pending self-update
				// record.
				if (!_Result && mp_State.m_bStoppingApp)
				{
					DMibLogWithCategory
						(
							Malterlib/Cloud/AppManager
							, Info
							, "Not recording the result of the pending self update, since the AppManager stopped during startup: {}"
							, _Result.f_GetExceptionStr()
						)
					;
					return;
				}

				if (!_Result)
				{
					CStr Error = fg_Format("Pending self update failed: {}", fsp_LimitErrorLogSize(_Result.f_GetExceptionStr(), 128));
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "{}", Error);
					fp_OnUpdateEvent(pUpdateState, EUpdateStage::EUpdateStage_Failed, Error) > fg_TempCopy(fOnRecorded);
					return;
				}

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pending self update finished");
				fp_OnUpdateEvent(pUpdateState, EUpdateStage::EUpdateStage_Finished, {}) > fg_TempCopy(fOnRecorded);
			}
		;
	}

	CEJsonSortedYaml CAppManagerActor::fsp_PendingSelfUpdateRecord(CUpdateApplicationState const &_State)
	{
		CEJsonSorted PendingSelfUpdate =
			{
				"Name"_= _State.m_pApplication->m_Name
				, "VersionID"_= _State.m_VersionID.f_ToJson()
				, "VersionTime"_= _State.m_VersionTime
				, "VersionRetrySequence"_= _State.m_VersionRetrySequence
				, "StartUpdateTime"_= _State.m_StartUpdateTime
				, "UniqueUpdateID"_= _State.m_UniqueUpdateID
			}
		;

		return CEJsonSortedYaml::fs_FromCompatible(fg_Move(PendingSelfUpdate));
	}

	// The record must contain the application name, version ID, version time and retry sequence. Older state files can omit the start time and update ID.
	auto CAppManagerActor::fsp_PendingSelfUpdateFromRecord(CEJsonSortedYaml const &_Record) -> CPendingSelfupdate
	{
		CPendingSelfupdate PendingSelfUpdate;
		PendingSelfUpdate.m_Name = _Record["Name"].f_String();
		PendingSelfUpdate.m_VersionID = CVersionManager::CVersionIDAndPlatform::fs_FromJson(_Record["VersionID"]);
		PendingSelfUpdate.m_VersionTime = _Record["VersionTime"].f_Date();
		PendingSelfUpdate.m_VersionRetrySequence = _Record["VersionRetrySequence"].f_Integer();
		if (auto *pValue = _Record.f_GetMember("StartUpdateTime"))
			PendingSelfUpdate.m_StartUpdateTime = pValue->f_Date();
		if (auto *pValue = _Record.f_GetMember("UniqueUpdateID"))
			PendingSelfUpdate.m_UniqueUpdateID = pValue->f_String();

		return PendingSelfUpdate;
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DeferToNextRestart(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CCanDestroyTracker> _pCanDestroy)
	{
		mp_State.m_StateDatabase.m_Data["PendingSelfUpdateProcess"] = fsp_PendingSelfUpdateRecord(*_pState);
		mp_State.m_StateDatabase.m_Data.f_RemoveMember("DeferredSelfUpdateProcess");

		co_await (fp_SaveStateDatabase() % "Failed save state database");
		co_return {};
	}

	// Save the attempt when shutdown interrupts a migrated self-update before launch. The next self-update can report it from a
	// replacement process or from the current AppManager if no restart is needed.
	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DeferSelfUpdateToNextStart(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		mp_State.m_StateDatabase.m_Data["DeferredSelfUpdateProcess"] = fsp_PendingSelfUpdateRecord(*_pState);

		co_await (fp_SaveStateDatabase() % "Failed save state database");
		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplicationRunProcess(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_None, {});
		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_SyncStart, {});

		_pState->m_fOnInfo("Change encryption");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_ChangeEncryption, {});

		if (auto pException = _pState->f_CheckAbort())
			co_return pException;

		co_await (fp_ChangeEncryption(_pState->m_pApplication, EEncryptOperation_Open, false) % "Failed to open encryption");

		_pState->m_bUnencrypted = true;

		co_await (fp_UpdateApplication_DownloadVersion(_pState) % "Failed to download version");
		co_await (fp_UpdateApplication_Unpack(_pState) % "Failed to unpack application");

		if (_pState->m_bDryRun)
		{
			_pState->m_fOnInfo("Skipping stop, update and restart because of dry run");
			co_return {};
		}

		co_await (fp_UpdateApplication_StopOldApp(_pState) % "Failed to stop old app");
		co_await (fp_UpdateApplication_PreUpdate(_pState) % "Failed pre update app");
		co_await (fp_UpdateApplication_UpdateApplicationFiles(_pState) % "Failed to update application files");
		co_await (fp_UpdateApplication_SaveApplicationState(_pState) % "Failed to save application state");
		co_await (fp_UpdateApplication_PostUpdate(_pState) % "Failed post update");

		auto &Application = *_pState->m_pApplication;
		Application.m_LastMigratedVersion = Application.m_LastInstalledVersion;
		Application.m_LastMigratedVersionInfo = Application.m_LastInstalledVersionInfo;
		_pState->m_bMigrationPending = false;
		Application.m_bPreventLaunch_Update = false; // Set when the parent was removed at the end of the migration

		Application.m_bJustUpdated = true;
		if (Application.m_Settings.m_bSelfUpdateSource)
			_pState->m_bReplacedSelfUpdateSource = true;

		co_await (fp_UpdateApplicationJson(_pState->m_pApplication) % "Failed to save application state");
		_pState->m_pApplication->m_bUpdateHoldsReboot = false;

		auto pCanDestroy = mp_pCanDestroy;
		if (!pCanDestroy || mp_State.m_bStoppingApp)
			co_return DErrorInstance("Application stopped");

		bool bQuitManager = co_await (fp_UpdateApplication_StartNewApp(_pState) % "Failed to start new app. Will retry periodically");

		if (!_pState->m_pApplication->m_bDeleted && bQuitManager)
			co_await fp_UpdateApplication_DeferToNextRestart(_pState, pCanDestroy);
		else
			co_await (fp_UpdateApplication_PostLaunch(_pState) % "Failed post launch");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_Unpack(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Extracting application to temporary directory");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_Unpack, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		bool bRemoteStorage = (bool)State.m_pRemoteStorageEnvironment;

		// Keep the environment staging lease until blocking writes finish. Unmounting storage earlier can redirect paths onto the host
		// mount point.
		CEnvironmentLease HostStaging;

		if (bRemoteStorage)
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
			{
				State.m_bRefusedBeforeStop = true;
				co_return DMibErrorInstance(Error);
			}

			HostStaging = State.m_pRemoteStorageEnvironment->f_HoldForHostStaging();
		}

		CStr TemporaryDirectoryRoot;
		if (bRemoteStorage)
			TemporaryDirectoryRoot = mp_pEnvironmentManager->f_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / State.m_pApplication->m_Name / "Unpack";
		else
			TemporaryDirectoryRoot = State.m_pApplication->f_GetDirectory() / "TempVersion";
		CStr BuggyTemporaryDirectoryRoot = State.m_pApplication->f_GetDirectory() / "{}";
		CStr TemporaryDirectory = TemporaryDirectoryRoot / fg_FastRandomID();
		State.m_TempraryPath = TemporaryDirectory;
		State.m_TemporaryDirectoryCleanup = g_BlockingActorSubscription / [TemporaryDirectory, pDeleted = State.m_pApplication->m_pDeletedFlag]
			{
				fsp_CleanUpStagingDirectory(TemporaryDirectory, !pDeleted->f_Load());
			}
		;

		auto Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings;

		if (bRemoteStorage)
		{
			Settings.m_RunAsUser = {};
			Settings.m_RunAsGroup = {};
		}

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [=, OutputDirectory = State.m_pApplication->f_GetDirectory(), fOnInfo = State.m_fOnInfo, pUniqueUserGroup = mp_pUniqueUserGroup]()
					{
						if (!bRemoteStorage)
							fsp_CreateApplicationUserGroup(Settings, fOnInfo, OutputDirectory / ".home", pUniqueUserGroup);

						try
						{
							if (CFile::fs_FileExists(TemporaryDirectoryRoot))
								CFile::fs_DeleteDirectoryRecursive(TemporaryDirectoryRoot);
							if (!bRemoteStorage && CFile::fs_FileExists(BuggyTemporaryDirectoryRoot))
								CFile::fs_DeleteDirectoryRecursive(BuggyTemporaryDirectoryRoot);
						}
						catch (CExceptionFile const &_Exception)
						{
							[[maybe_unused]] auto &Exception = _Exception;
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up old temp unpack: {}", Exception);
						}
					}
				)
			;
		}

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CStr UnpackSource = co_await fp_PreparePackageSource(State.m_SourcePath, TemporaryDirectory, State.m_pApplication->m_Name, State.m_fOnInfo, State.m_pApplication);

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			State.m_Files = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [=, AllowSourceExist = State.m_AllowSourceExist, pUniqueUserGroup = mp_pUniqueUserGroup, pAbort = mp_pAbortFileReplacements]()
					{
						CPackageInstaller::COptions Options;
						Options.m_Source = UnpackSource;
						Options.m_Destination = TemporaryDirectory;
						Options.m_Settings = Settings;
						Options.m_AllowExist = AllowSourceExist;
						Options.m_pUniqueUserGroup = pUniqueUserGroup;
						Options.m_pAbort = pAbort;
						Options.m_bEnvironmentManagedStorage = bRemoteStorage;

						return CPackageInstaller(fg_Move(Options)).f_Install();
					}
				)
			;
		}

		HostStaging.f_Release();

		if (!bRemoteStorage || State.m_bDryRun)
			co_return {};

		// Record the stop count before staging starts so failure handling can detect a stop even if staging fails before dispatch.
		State.m_nStageEnvironmentStops = State.m_pRemoteStorageEnvironment->m_nStops;
		auto StageResult = co_await mp_pEnvironmentManager->f_StageApplicationInEnvironment(_pState, State.m_pRemoteStorageEnvironment).f_Wrap();

		// Use the environment state at the time of failure to decide whether staging should be retried.
		auto &RemoteStorageEnvironment = *State.m_pRemoteStorageEnvironment;
		bool bRefusesFileApplies = RemoteStorageEnvironment.f_RefusesFileApplies();
		if (!StageResult && !State.f_CheckAbort() && mp_pEnvironmentManager->f_EnvironmentRefusesUpdate(State.m_pRemoteStorageEnvironment, State.m_nStageEnvironmentStops))
		{
			State.m_bRefusedBeforeStop = true;

			if (bRefusesFileApplies)
				co_return DMibErrorInstance("Environment '{}' is stopping: {}"_f << RemoteStorageEnvironment.m_Name << StageResult.f_GetExceptionStr());
		}

		co_return fg_Move(StageResult);
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_StopOldApp(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Stopping old application");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_StopOldApp, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		if (State.m_pRemoteStorageEnvironment && mp_pEnvironmentManager->f_EnvironmentRefusesUpdate(State.m_pRemoteStorageEnvironment, State.m_nStageEnvironmentStops))
		{
			auto &Environment = *State.m_pRemoteStorageEnvironment;
			State.m_bRefusedBeforeStop = true;

			if (Environment.f_RefusesFileApplies())
				co_return DMibErrorInstance("Environment '{}' is stopping"_f << Environment.m_Name);

			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentStagingStorage(Environment); !Error.f_IsEmpty())
				co_return DMibErrorInstance(Error);

			co_return DMibErrorInstance("Environment '{}' is stopped or being restarted"_f << Environment.m_Name);
		}

		if (fp_RebootRefusesUpdate(*State.m_pApplication))
		{
			State.m_bRefusedBeforeStop = true;
			co_return DMibErrorInstance("The host is about to reboot");
		}

		// A reboot after the stop would leave the application blocked from launching, or launch the new version before its data is migrated
		State.m_pApplication->m_bUpdateHoldsReboot = true;

		TCAsyncResult<uint32> ExitStatus = co_await State.m_pApplication->f_Stop(EStopFlag_PreventLaunchUpdate).f_Wrap();

		NStr::CStr Error = fp_GetApplicationStopErrors(ExitStatus, State.m_pApplication->m_Name);

		if (!Error.f_IsEmpty())
			State.m_Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return DMibErrorInstance("Failed to exit old application, aborting update");

		// The stop succeeds without its agent when that was disconnected, but the application can still run in a virtual machine in a window
		if (auto pEnvironment = State.m_pRemoteStorageEnvironment)
		{
			// After a forced removal, the name can belong to a new application
			if (auto pException = State.f_CheckAbort())
				co_return pException;

			if (!pEnvironment->m_AgentInterface)
				co_return DMibErrorInstance("The agent of environment '{}' disconnected while the old application was stopped"_f << pEnvironment->m_Name);

			++State.m_pApplication->m_nGuestWaits;
			auto EndGuestWait = g_OnScopeExit / [pApplication = State.m_pApplication]
				{
					--pApplication->m_nGuestWaits;
				}
			;

			auto StopResult = co_await pEnvironment->f_EndWithAgent<uint32>
				(
					[&]
					{
						return pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
							(State.m_pApplication->m_Name)
							.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
						;
					}
				)
				.f_Wrap()
			;

			if (!StopResult)
				co_return DMibErrorInstance("Failed to confirm that the old application stopped: {}"_f << fg_AppManager_SanitizeGuestError(StopResult.f_GetExceptionStr(), 16 * 1024));
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_PreUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Pre update");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_PreUpdateScript, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		if (!State.m_pApplication->m_Settings.m_UpdateScripts.f_GetScript(EUpdateScript_PreUpdate).f_IsEmpty())
			State.m_bPreUpdateScriptStarted = true;

		// The pre-update script prepares the installed version under its current account. The staged files can already belong to the next
		// version's account.
		co_await fp_RunUpdateScript
			(
				State.m_pApplication
				, EUpdateScript_PreUpdate
				, State.m_TempraryPath
				, State.m_VersionID
				, State.m_pVersionInfo.f_Get()
				, State.m_LastInstalledVersion
				, State.m_LastInstalledVersionInfo
				, State.m_pStopwatch->f_GetTime()
				, true
			)
		;
		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_UpdateApplicationFiles(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Updating application files");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_UpdateApplicationFiles, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		// Clear the launch flag so an interrupted replacement cannot apply a mixture of builds to AppManager.
		if (State.m_pApplication->m_bJustUpdated)
		{
			State.m_pApplication->m_bJustUpdated = false;
			co_await (fp_UpdateApplicationJson(State.m_pApplication) % "Failed to save application state");

			if (auto pException = State.f_CheckAbort())
				co_return pException;
		}

		if (State.m_pRemoteStorageEnvironment)
		{
			auto pEnvironment = State.m_pRemoteStorageEnvironment;

			++State.m_pApplication->m_nGuestWaits;
			auto EndGuestWait = g_OnScopeExit / [pApplication = State.m_pApplication]
				{
					--pApplication->m_nGuestWaits;
				}
			;

			co_await mp_pEnvironmentManager->f_EnsureEnvironmentStarted(pEnvironment);

			if (auto pException = State.f_CheckAbort())
				co_return pException;

			if (!pEnvironment->m_AgentInterface)
				co_return DMibErrorInstance("The environment agent is not connected");

			if (pEnvironment->f_RefusesFileApplies())
				co_return DMibErrorInstance("Environment '{}' is stopping"_f << pEnvironment->m_Name);

			auto &Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings;

			CAppManagerEnvironmentInterface::CApplicationApply Apply;
			Apply.m_Name = State.m_pApplication->m_Name;
			Apply.m_StageID = State.m_AgentStageID;
			Apply.m_Files = State.m_Files;
			Apply.m_OldFiles = State.m_pApplication->m_Files;
			Apply.m_RunAsUser = Settings.m_RunAsUser;
			Apply.m_RunAsGroup = Settings.m_RunAsGroup;
			Apply.m_bRunAsUserHasShell = Settings.m_bRunAsUserHasShell;

			if (State.m_pVersionInfo && State.m_pVersionInfo->m_ExtraInfo.f_IsValid())
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode the extra info of the version");
				Apply.m_VersionExtraInfo = State.m_pVersionInfo->m_ExtraInfo.f_ToString(nullptr);
			}

			// Check the distributed app's stopping flag because shutdown marks running updates cancelled later.
			if (mp_State.m_bStoppingApp)
				co_return DMibErrorInstance("AppManager stopped");

			// Let the host save matching state if the apply succeeds during shutdown.
			State.m_bReplacingFiles = true;
			auto FileApply = pEnvironment->f_HoldForFileApply();

			auto ApplyResult = co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ApplyApplicationFiles)
				(fg_Move(Apply))
				.f_Timeout(60.0 * 60.0, "Timed out applying the application files in the environment (1 hour)")
				.f_Wrap()
			;

			if (!ApplyResult)
				co_return DMibErrorInstance(fg_AppManager_SanitizeGuestError(ApplyResult.f_GetExceptionStr(), 16 * 1024));

			State.m_AgentStageCleanup.f_Clear();

			State.m_pApplication->m_Files = State.m_Files;
			State.f_SetFilesInstalled();

			co_return {};
		}

		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("AppManager stopped");

		State.m_bReplacingFiles = true;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			// A failed replacement can leave new entries outside the installed path list. A later update can encounter them as untracked
			// files or directories.
			auto InstalledFiles = co_await
				(
					g_Dispatch(BlockingActorCheckout) /
					[
						OutputDirectory = State.m_pApplication->f_GetDirectory()
						, TemporaryDirectory = State.m_TempraryPath
						, OldFiles = State.m_pApplication->m_Files
						, Files = State.m_Files
						, pAbort = mp_pAbortFileReplacements
					]
					{
						return fg_AppManager_ReplaceApplicationFiles(OutputDirectory, TemporaryDirectory, OldFiles, Files, pAbort.f_Get());
					}
				)
			;

			// Record the installed paths before changing ownership so cleanup still knows them if ownership changes fail. Leave .home and
			// .tmp out of package cleanup.
			State.m_Files.f_Clear();
			for (auto &File : InstalledFiles)
			{
				if (!fg_AppManager_IsInPrivateDirectory(File))
					State.m_Files.f_Insert(File);
			}
			State.m_pApplication->m_Files = State.m_Files;

			// A new application can already use the directory after a forced removal. A child whose parent is removed stays registered, so
			// its new files are still recorded.
			if (State.m_pApplication->m_bDeleted)
				co_return DMibErrorInstance("Application has been deleted, aborting");

			if (!State.m_pApplication->f_IsRemoving() && !State.f_IsParentReplaced())
			{
				State.m_pApplication->m_LowPortExecutablesToGrant = co_await
					(
						g_Dispatch(BlockingActorCheckout) /
						[
							OutputDirectory = State.m_pApplication->f_GetDirectory()
							, Files = fg_Move(InstalledFiles)
							, pApplication = State.m_pApplication
							, Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings
							, VersionInfo = State.m_pApplication->m_LastTriedInstalledVersionInfo
							, pUniqueUserGroup = mp_pUniqueUserGroup
							, fOnInfo = State.m_fOnInfo
							, pAbort = mp_pAbortFileReplacements
						]
						{
							return fsp_UpdateApplicationFilePermissions
								(
									OutputDirectory
									, pApplication
									, Settings
									, VersionInfo
									, Files
									, pUniqueUserGroup
									, fOnInfo
									, EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup
									, pAbort.f_Get()
								)
							;
						}
					)
				;
				if (!State.f_IsParentReplaced())
					State.f_SetFilesInstalled();
			}
		}

		if (State.m_TemporaryDirectoryCleanup)
			co_await State.m_TemporaryDirectoryCleanup->f_Destroy();
		if (State.m_DownloadDirectoryCleanup)
			co_await State.m_DownloadDirectoryCleanup->f_Destroy();
		State.m_DownloadDirectoryCleanup.f_Clear();
		State.m_TemporaryDirectoryCleanup.f_Clear();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_SaveApplicationState(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		// Save settings and version to match the replaced files even if cancellation or the notification fails. Save outside the
		// cancellation scope so a later check cannot replace the notification result.
		TCAsyncResult<void> EventResult;
		{
			auto OnResume = co_await fg_OnResume
				(
					[&]() -> CExceptionPointer
					{
						if (State.m_pApplication->m_bDeleted)
							return DMibErrorInstance("Application has been deleted, aborting");

						return {};
					}
				)
			;

			State.m_fOnInfo("Saving application state");

			if (auto pException = State.f_CheckAbortInstalled())
				EventResult.f_SetException(fg_Move(pException));
			else
				EventResult = co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_SaveApplicationState, {}).f_Wrap();
		}

		bool bSettingsChange = false;
		if (State.m_pNewSettings)
		{
			State.m_pApplication->m_Settings = *State.m_pNewSettings;
			bSettingsChange = true;
		}

		if (State.m_fUpdateVersionInfo)
		{
			State.m_fUpdateVersionInfo();
			bSettingsChange = true;

			fp_VersionManagerSubscribePlatforms({State.m_pApplication->m_LastInstalledVersion.m_Platform})
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to subscribe to the versions of a new platform")
			;
		}

		if (bSettingsChange)
			fp_SendAppChange_AddedOrChanged(*State.m_pApplication);

		// If notification failed or the operator cancelled before this check, keep launches blocked across restarts. Shutdown lets a
		// replacement already in progress finish, subject to the deadline.
		if (EventResult && !State.f_CheckAbortInstalled())
			State.m_pApplication->m_bPreventLaunch_Update = false;

		co_await fp_UpdateApplicationJson(State.m_pApplication);

		if (!EventResult)
			co_return EventResult.f_GetException();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_PostUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbortInstalled())
			co_return pException;

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_PostUpdateScript, {});

		if (auto pException = State.f_CheckAbortInstalled())
			co_return pException;

		auto ScriptResult = co_await fp_RunUpdateScript
			(
				State.m_pApplication
				, EUpdateScript_PostUpdate
				, CStr{}
				, State.m_VersionID
				, State.m_pVersionInfo.f_Get()
				, State.m_LastInstalledVersion
				, State.m_LastInstalledVersionInfo
				, State.m_pStopwatch->f_GetTime()
				, true
			)
			.f_Wrap()
		;

		// A failed migration must not become a pending self-update. Only successfully migrated files can replace AppManager.
		if (!ScriptResult)
			co_return ScriptResult.f_GetException();

		co_return {};
	}

	TCFuture<bool> CAppManagerActor::fp_UpdateApplication_StartNewApp(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		// The new version is installed and migrated, so removing the parent only postpones the launch until the parent is added again
		auto fPostponeLaunch = [&]() -> bool
			{
				if (!State.f_ContinuesWithoutParent() || State.m_pApplication->m_Settings.m_bSelfUpdateSource)
					return false;

				State.m_fOnInfo("Launch postponed because the parent application was removed");
				State.m_bLaunchPostponed = true;
				State.m_pApplication->m_bAutoStart = true;

				return true;
			}
		;

		if (fPostponeLaunch())
			co_return false;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Launching updated application");
		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_StartNewApp, {});

		if (fPostponeLaunch())
			co_return false;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		if (mp_State.m_bStoppingApp)
			co_return DErrorInstance("Application stopped");

		CStr Message;
		CAppManagerInterface::EStatusSeverity Severity;

		State.m_pApplication->m_bPreventLaunch_DelayAfterFailure = false;

		bool bNeedsEncryption = false;
		if (!State.m_pApplication->f_DependenciesSatisfied(Message, Severity, bNeedsEncryption))
		{
			State.m_fOnInfo(fg_Format("Application was successfully updated to version {}. Launch skipped because of missing dependency: {}", State.m_VersionID, Message));

			fp_SetAppLaunchStatus(State.m_pApplication, Message, Severity);

			State.m_pApplication->m_bAutoStart = true;
			if (State.m_pApplication->f_IsStoppedByRemoval())
				State.m_bLaunchPostponed = true;

			co_return false;
		}

		State.m_nLaunchDependencyRemovals = State.m_pApplication->m_nDependencyRemovals;
		auto LaunchResult = co_await fp_LaunchApp(State.m_pApplication, false).f_Wrap();
		bool bLaunchFailed = !LaunchResult || !LaunchResult->m_StartupError.f_IsEmpty();
		if (bLaunchFailed && fPostponeLaunch())
			co_return false;

		// The removal of a dependency stops this application, which doesn't make the installed version a failed one
		if
		(
			bLaunchFailed
			&& State.m_pApplication->m_nDependencyRemovals != State.m_nLaunchDependencyRemovals
			&& !State.m_pApplication->m_Settings.m_bSelfUpdateSource
			&& !State.f_CheckAbort()
		)
		{
			State.m_fOnInfo("Launch postponed because an application it depends on was removed");
			State.m_bLaunchPostponed = true;
			State.m_pApplication->m_bAutoStart = true;

			co_return false;
		}

		if (!LaunchResult)
			co_return LaunchResult.f_GetException();

		CAppLaunchResult AppLaunchResult = fg_Move(*LaunchResult);

		if (!AppLaunchResult.m_StartupError.f_IsEmpty())
		{
			CStr ErrorScriptParameter = "Error starting updated application: {}"_f << AppLaunchResult.m_StartupError;

			// The failed update runs the error script
			if (!AppLaunchResult.m_bQuitManager || State.m_pApplication->f_IsRemoving())
			{
				State.m_ErrorScriptParameter = ErrorScriptParameter;
				co_return DMibErrorInstance(AppLaunchResult.m_StartupError);
			}

			fp_RunUpdateScript
				(
					State.m_pApplication
					, EUpdateScript_OnError
					, ErrorScriptParameter
					, State.m_VersionID
					, State.m_pVersionInfo.f_Get()
					, State.m_LastInstalledVersion
					, State.m_LastInstalledVersionInfo
					, State.m_pStopwatch->f_GetTime()
					, false
				)
				> fg_LogError("Malterlib/Cloud/AppManager", "Error script failed")
			;
		}

		State.m_fOnInfo(fg_Format("Application was successfully updated to version {}", State.m_VersionID));

		co_return AppLaunchResult.m_bQuitManager;
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_PostLaunch(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		// The update of a child has finished also when its parent is being removed
		auto fCheckAbort = [&]() -> CExceptionPointer
			{
				if (State.f_ContinuesWithoutParent())
					return nullptr;

				return State.f_CheckAbort();
			}
		;

		if (auto pException = fCheckAbort())
			co_return pException;

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_PostLaunch, {});

		if (auto pException = fCheckAbort())
			co_return pException;

		// A removal since the launch began stopped the application or kept it from launching, and it starts again after this update
		if (State.m_pApplication->m_nDependencyRemovals != State.m_nLaunchDependencyRemovals)
			State.m_bLaunchPostponed = true;

		TCAsyncResult<void> ScriptResult;
		if (State.m_bLaunchPostponed)
			ScriptResult.f_SetResult(); // The script can wait for the application, which only starts after this update has ended
		else
		{
			ScriptResult = co_await fp_RunUpdateScript
				(
					State.m_pApplication
					, EUpdateScript_PostLaunch
					, CStr{}
					, State.m_VersionID
					, State.m_pVersionInfo.f_Get()
					, State.m_LastInstalledVersion
					, State.m_LastInstalledVersionInfo
					, State.m_pStopwatch->f_GetTime()
					, true
				)
				.f_Wrap()
			;
		}

		if (!ScriptResult)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Post launch script failed: {}", ScriptResult.f_GetExceptionStr());

		if (State.m_pApplication->m_bDeleted || State.m_pApplication->m_bForceRemoving)
			co_return DMibErrorInstance("The application is being removed, aborting");

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_Finished, {}).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed waiting for finished event");

		// Without its parent, the agent can be on storage that is closed, and a restart would leave the environments stopped
		if (State.m_pApplication->f_IsParentRemoved())
			State.m_pApplication->m_bAgentRestartPending = true;
		else if (!State.m_pApplication->f_IsRemoving())
			mp_pEnvironmentManager->f_RestartEnvironmentsForAgentApplication(_pState->m_pApplication->m_Name);

		co_return {};
	}
}
