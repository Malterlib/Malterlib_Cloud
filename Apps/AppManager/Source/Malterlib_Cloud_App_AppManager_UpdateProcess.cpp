// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/LogError>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Cloud/FileTransfer>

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
		pUpdateState->m_bSetLastTried = true;
		pUpdateState->m_bPendingSelfUpdate = true;
		pUpdateState->m_fOnInfo = [Name = (*pApplication)->m_Name](CStr const &_Info)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Pending self update '{}': {}", Name, _Info);
			}
		;

		// The startup callback holds the update state until the update-event coroutine takes ownership.
		mp_pPendingSelfUpdate = pUpdateState.f_Weak();

		// Keep automatic updates blocked until the attempt to record the result returns because file replacement alone does not finish
		// installation.
		auto fOnRecorded = [CleanupAutoUpdate](TCAsyncResult<void> &&_Result)
			{
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to record the result of the pending self update: {}", _Result.f_GetExceptionStr());
			}
		;

		fg_Move(mp_InitialStartupResultFuture) > [this, pUpdateState, fOnRecorded](TCAsyncResult<void> &&_Result)
			{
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

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DeferToNextRestart(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CCanDestroyTracker> _pCanDestroy)
	{
		auto &Application = *_pState->m_pApplication;

		CEJsonSorted PendingSelfUpdate =
			{
				"Name"_= Application.m_Name
				, "VersionID"_= _pState->m_VersionID.f_ToJson()
				, "VersionTime"_= _pState->m_VersionTime
				, "VersionRetrySequence"_= _pState->m_VersionRetrySequence
				, "StartUpdateTime"_= _pState->m_StartUpdateTime
				, "UniqueUpdateID"_= _pState->m_UniqueUpdateID
			}
		;

		mp_State.m_StateDatabase.m_Data["PendingSelfUpdateProcess"] = CEJsonSortedYaml::fs_FromCompatible(fg_Move(PendingSelfUpdate));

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

		// A package without version info doesn't tell which version its scripts migrated to, so the last migrated version stays.
		if (_pState->m_VersionID.f_IsValid())
		{
			auto &Application = *_pState->m_pApplication;
			Application.m_LastMigratedVersion = Application.m_LastInstalledVersion;
			Application.m_LastMigratedVersionInfo = Application.m_LastInstalledVersionInfo;
			co_await (fp_UpdateApplicationJson(_pState->m_pApplication) % "Failed to save application state");
		}

		auto pCanDestroy = mp_pCanDestroy;
		if (!pCanDestroy)
			co_return DErrorInstance("Application stopped");

		bool bQuitManager = co_await (fp_UpdateApplication_StartNewApp(_pState) % "Failed to start new app. Will retry periodically");

		if (!_pState->m_pApplication->m_bDeleted && bQuitManager)
			co_await fp_UpdateApplication_DeferToNextRestart(_pState, pCanDestroy);
		else
			co_await (fp_UpdateApplication_PostLaunch(_pState) % "Failed post launch");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_DownloadVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CVersionManager::CVersionInformation VersionInfo;

		if (!State.m_SourcePath.f_IsEmpty())
		{
			// The agent distribution must match the platform in the package metadata.
			CStr AgentPlatform = State.m_pApplication->f_AgentDistributionPlatform();

			// The operator must keep the package unchanged between reading its metadata and unpacking its files.
			auto PackageInfo = co_await fp_ReadPackageVersionInfo(State.m_SourcePath, State.m_fOnInfo);
			if (!PackageInfo)
			{
				if (!AgentPlatform.f_IsEmpty())
					co_return DMibErrorInstance("The package has no readable version info, which application '{}' needs for its agent platform"_f << State.m_pApplication->m_Name);

				co_return {};
			}

			// A copied package can have different file times from the uploaded build. Preserve the recorded installed time for the same version
			// so the copy's file times do not change its ordering. A build replaced under the same version ID is identified by that ID, so a
			// package of the replacement keeps the installed time too.
			auto &Installed = *State.m_pApplication;
			if (PackageInfo->m_VersionID == Installed.m_LastInstalledVersion && Installed.m_LastInstalledVersionInfo.m_Time.f_IsValid())
				PackageInfo->m_VersionInfo.m_Time = Installed.m_LastInstalledVersionInfo.m_Time;

			// The versions of another application don't compare with those the update source offers, so such a package installs its files without
			// its version info and settings, and an agent distribution refuses it
			auto &VersionManagerApplication = State.m_pApplication->m_Settings.m_VersionManagerApplication;
			if (!VersionManagerApplication.f_IsEmpty() && PackageInfo->m_Application != VersionManagerApplication)
			{
				CStr Mismatch
					= "The package is for application '{}', but application '{}' updates from version manager application '{}'"_f
					<< PackageInfo->m_Application
					<< State.m_pApplication->m_Name
					<< VersionManagerApplication
				;

				if (!AgentPlatform.f_IsEmpty())
					co_return DMibErrorInstance(Mismatch);

				State.m_fOnInfo("{}, so its version info isn't applied"_f << Mismatch);
				co_return {};
			}

			if (!AgentPlatform.f_IsEmpty() && PackageInfo->m_VersionID.m_Platform != AgentPlatform)
			{
				co_return DMibErrorInstance
					(
						"The package is for platform '{}', but application '{}' provides the agent for platform '{}'"_f
						<< PackageInfo->m_VersionID.m_Platform
						<< State.m_pApplication->m_Name
						<< AgentPlatform
					)
				;
			}

			// Keep the package time for later update selection. For a selected candidate with a higher ID on the same branch, fp_FindVersion
			// skips the final comparison against the installed timestamp.
			State.m_VersionID = PackageInfo->m_VersionID;
			State.m_VersionTime = PackageInfo->m_VersionInfo.m_Time;
			VersionInfo = fg_Move(PackageInfo->m_VersionInfo);
		}
		else
		{
			State.m_fOnInfo(fg_Format("Downloading version '{}' from version managers", State.m_VersionID));

			co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_DownloadVersion, {});

			if (auto pException = State.f_CheckAbort())
				co_return pException;

			// Guest-managed applications have no host application directory. Stage their downloads under the host's environment storage.
			if (State.m_pRemoteStorageEnvironment)
			{
				if (CStr Error = fp_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
					co_return DMibErrorInstance(Error);
			}

			CStr DownloadDirectoryRoot;
			if (State.m_pRemoteStorageEnvironment)
				DownloadDirectoryRoot = fp_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / State.m_pApplication->m_Name / "Download";
			else
				DownloadDirectoryRoot = State.m_pApplication->f_GetDirectory() / "TempVersionDownload";
			CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();
			State.m_SourcePath = DownloadDirectory;
			State.m_AllowSourceExist[DownloadDirectoryRoot];

			State.m_DownloadDirectoryCleanup = g_BlockingActorSubscription / [DownloadDirectoryRoot]
				{
					try
					{
						if (CFile::fs_FileExists(DownloadDirectoryRoot))
							CFile::fs_DeleteDirectoryRecursive(DownloadDirectoryRoot);
					}
					catch (CExceptionFile const &_Exception)
					{
						[[maybe_unused]] auto &Exception = _Exception;
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up version download: {}", Exception);
					}
				}
			;

			VersionInfo = co_await fp_DownloadApplication(State.m_pApplication->m_Settings.m_VersionManagerApplication, State.m_VersionID, DownloadDirectory);

			State.m_fOnInfo(fg_Format("Application downloaded, unpacking"));
		}

		auto &Application = *State.m_pApplication;

		if (Application.m_bDeleted)
			co_return DMibErrorInstance("Application has been deleted, aborting");

		State.m_pVersionInfo = fg_Construct(VersionInfo);

		for (auto &Tag : State.m_RequiredTags)
		{
			if (!VersionInfo.m_Tags.f_FindEqual(Tag))
				co_return DMibErrorInstance(fg_Format("Missing required tag: '{}'", Tag));
		}

		if (State.m_bDryRun)
			co_return {};

		// Agent distribution settings describe the guest platform and must not be applied on the host.
		bool bAgentDistribution = !Application.f_AgentDistributionPlatform().f_IsEmpty();

		if (State.m_bUpdateSettings && !bAgentDistribution)
		{
			CApplicationSettings NewSettings = Application.m_Settings;
			EApplicationSetting NewChangedSettings = EApplicationSetting_None;

			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to get settings from version info");
				NewSettings.f_FromVersionInfo(VersionInfo, NewChangedSettings);
			}

#ifdef DPlatformFamily_Windows
			// Generate a password whenever the new run-as account does not exist. An update cannot change an existing account's password. Obtain
			// it from the package, this process's generated passwords or another application using the account, and refuse the update if none
			// supplies it, as after a restart following a failed update that created the account. Packages keep the spelling of their run-as
			// account, so names compare as they are spelled.
			if (!NewSettings.m_RunAsUser.f_IsEmpty() && NewSettings.m_RunAsUser != Application.m_Settings.m_RunAsUser)
			{
				bool bAccountExists = false;
				{
					auto CaptureScope = co_await (g_CaptureExceptions % "Failed to look up the account of the run-as user");

					CStr UserID;
					bAccountExists = NSys::fg_UserManagement_UserExists(mp_pUniqueUserGroup->f_GetUser(NewSettings.m_RunAsUser), UserID);
				}

				// Updates of applications that switch to the same new account at the same time share a password, and so does a retry in this
				// process after an update that created the account failed. When both create the account at once, one fails and its retry
				// finds the account with the shared password. An add generates its own password, so an administrator doesn't add an
				// application for an account while an update switches another application to it.
				auto *pGeneratedPassword = mp_GeneratedRunAsPasswords.f_FindEqual(NewSettings.m_RunAsUser);

				if (!bAccountExists)
				{
					if (!pGeneratedPassword)
					{
						pGeneratedPassword = &mp_GeneratedRunAsPasswords[NewSettings.m_RunAsUser];
						*pGeneratedPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";
					}

					NewSettings.m_RunAsUserPassword = *pGeneratedPassword;
				}
				else if (!(NewChangedSettings & EApplicationSetting_RunAsUserPassword) && pGeneratedPassword)
					NewSettings.m_RunAsUserPassword = *pGeneratedPassword;
				else if (!(NewChangedSettings & EApplicationSetting_RunAsUserPassword))
				{
					NewSettings.m_RunAsUserPassword.f_Clear();
					for (auto &pOtherApplication : mp_Applications)
					{
						auto &OtherSettings = pOtherApplication->m_Settings;
						if (OtherSettings.m_RunAsUser == NewSettings.m_RunAsUser && !OtherSettings.m_RunAsUserPassword.f_IsEmpty())
						{
							NewSettings.m_RunAsUserPassword = OtherSettings.m_RunAsUserPassword;
							break;
						}
					}

					if (NewSettings.m_RunAsUserPassword.f_IsEmpty())
						co_return DMibErrorInstance("The account of run-as user '{}' exists, but no application runs as it, so its password is unknown"_f << NewSettings.m_RunAsUser);
				}
			}
			else if (!NewSettings.m_RunAsUser.f_IsEmpty() && NewSettings.m_RunAsUserPassword.f_IsEmpty())
				NewSettings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";
#endif

			CStr Error;
			if (!NewSettings.f_Validate(Error))
				co_return DMibErrorInstance(fg_Format("Updating settings resulted in invalid settings: {}", Error));

			// Validate configured accounts here. Ownership changes can proceed without rechecking a Local environment added during the update.
			// Its next agent start rejects conflicting account settings.
			if (CStr AccountError = fp_CheckLocalEnvironmentApplicationAccount(Application.m_Name, NewSettings); !AccountError.f_IsEmpty())
				co_return DMibErrorInstance(fg_Format("Updating settings resulted in invalid settings: {}", AccountError));

			State.m_pNewSettings = fg_Construct(NewSettings);
		}

		// An explicit version request starts without the time of the build. Completion checks compare the installed build with the one applied.
		State.m_VersionTime = VersionInfo.m_Time;
		State.m_VersionRetrySequence = VersionInfo.m_RetrySequence;

		State.m_bSetLastTried = true;
		Application.m_LastTriedInstalledVersion = State.m_VersionID;
		Application.m_LastTriedInstalledVersionInfo = VersionInfo;
		Application.m_LastTriedInstalledVersionError.f_Clear();

		// The result of a self-update that startup finishes must not replace the result of this attempt, also after this attempt ends.
		if (auto pPending = mp_pPendingSelfUpdate.f_Lock(); pPending && pPending->m_pApplication.f_Get() == &Application)
			pPending->m_bSuperseded = true;

		State.m_fUpdateVersionInfo = [pApplication = State.m_pApplication, VersionID = State.m_VersionID, VersionInfo]
			{
				pApplication->m_LastInstalledVersion = VersionID;
				pApplication->m_LastInstalledVersionInfo = VersionInfo;
			}
		;

		co_await fp_UpdateApplicationJson(State.m_pApplication);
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

		// Changing environments can require different storage or owners and permission to use the destination. An automatic update has no caller
		// whose permission can be checked.
		if (State.m_pNewSettings && State.m_pNewSettings->m_LaunchEnvironment != State.m_pApplication->m_Settings.m_LaunchEnvironment)
		{
			co_return DMibErrorInstance
				(
					"The new version's settings change the launch environment to '{}'. Change it with --application-change-settings."_f << State.m_pNewSettings->m_LaunchEnvironment
				)
			;
		}

		bool bRemoteStorage = (bool)State.m_pRemoteStorageEnvironment;

		if (bRemoteStorage)
		{
			if (CStr Error = fp_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
				co_return DMibErrorInstance(Error);
		}

		CStr TemporaryDirectoryRoot;
		if (bRemoteStorage)
			TemporaryDirectoryRoot = fp_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / State.m_pApplication->m_Name / "Unpack";
		else
			TemporaryDirectoryRoot = State.m_pApplication->f_GetDirectory() / "TempVersion";
		CStr BuggyTemporaryDirectoryRoot = State.m_pApplication->f_GetDirectory() / "{}";
		CStr TemporaryDirectory = TemporaryDirectoryRoot / fg_FastRandomID();
		State.m_TempraryPath = TemporaryDirectory;
		State.m_TemporaryDirectoryCleanup = g_BlockingActorSubscription / [TemporaryDirectoryRoot]
			{
				try
				{
					if (CFile::fs_FileExists(TemporaryDirectoryRoot))
						CFile::fs_DeleteDirectoryRecursive(TemporaryDirectoryRoot);
				}
				catch (CExceptionFile const &_Exception)
				{
					[[maybe_unused]] auto &Exception = _Exception;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up temp unpack: {}", Exception);
				}
			}
		;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			State.m_Files = co_await
				(
					g_Dispatch(BlockingActorCheckout) /
					[
						=
						, Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings
						, OutputDirectory = State.m_pApplication->f_GetDirectory()
						, ApplicationName = State.m_pApplication->m_Name
						, fOnInfo = State.m_fOnInfo
						, AllowSourceExist = State.m_AllowSourceExist
						, SourcePath = State.m_SourcePath
						, pUniqueUserGroup = mp_pUniqueUserGroup
						, RootDirectory = mp_State.m_RootDirectory
					]
					() mutable
					{
						// For environment-managed storage, unpack without assigning host accounts. The agent resolves the guest users and groups
						// and assigns ownership.
						if (bRemoteStorage)
						{
							Settings.m_RunAsUser = {};
							Settings.m_RunAsGroup = {};
						}
						else
							fsp_CreateApplicationUserGroup(Settings, fOnInfo, OutputDirectory / ".home", pUniqueUserGroup);

						if (CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
						{
							auto Files = CFile::fs_FindFiles(SourcePath + "/*");
							if (Files.f_GetLen() == 1 && (Files[0].f_EndsWith(".tar.gz") || Files[0].f_EndsWith(".tar.zst") || Files[0].f_EndsWith(".tar")))
								SourcePath = Files[0];
						}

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

						TCVector<CStr> Files;
						CStr Output = fsp_UnpackApplication
							(
								RootDirectory
								, SourcePath
								, TemporaryDirectory
								, ApplicationName
								, Settings
								, Files
								, AllowSourceExist
								, false
								, bRemoteStorage
								, pUniqueUserGroup
							)
						;
						if (!Output.f_IsEmpty())
							fOnInfo(Output);
						return Files;
					}
				)
			;
		}

		// Staging starts and prepares the guest. Keep it out of a dry run.
		if (!bRemoteStorage || State.m_bDryRun)
			co_return {};

		co_return co_await fp_StageApplicationInEnvironment(_pState, State.m_pRemoteStorageEnvironment);
	}

	TCFuture<void> CAppManagerActor::fp_StageApplicationInEnvironment(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto &State = *_pState;

		++State.m_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [pApplication = State.m_pApplication]
			{
				--pApplication->m_nGuestWaits;
			}
		;

		// Leave transfer outside the cancellation scope so a failure can destroy the sender and finish functor.
		{
			auto OnResume = co_await fg_OnResume
				(
					[&]() -> CExceptionPointer
					{
						return State.f_CheckAbort();
					}
				)
			;

			State.m_fOnInfo("Transferring the application files into the environment");

			if (_pEnvironment->m_bStoppedManually)
				co_return DMibErrorInstance("Environment '{}' was stopped. Start it with --environment-start."_f << _pEnvironment->m_Name);

			co_await fp_EnsureEnvironmentStarted(_pEnvironment);

			// Account creation at the end of staging may depend on the environment's OS packages.
			co_await (fp_WaitForEnvironmentAgentConfiguration(_pEnvironment) % "Failed to configure the environment");
		}

		if (!_pEnvironment->m_AgentInterface)
			co_return DMibErrorInstance("The environment agent is not connected");

		State.m_StageSend = fg_ConstructActor<CFileTransferSend>(fg_TempCopy(State.m_TempraryPath));

		auto SendFilesResult = co_await fg_TempCopy(State.m_StageSend)(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions()).f_Wrap();
		if (!SendFilesResult)
		{
			if (State.m_StageSend)
				co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

			co_return SendFilesResult.f_GetException();
		}

		auto &Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings;

		CAppManagerEnvironmentInterface::CApplicationStage Stage;
		Stage.m_Name = State.m_pApplication->m_Name;
		Stage.m_RunAsUser = Settings.m_RunAsUser;
		Stage.m_RunAsGroup = Settings.m_RunAsGroup;
		Stage.m_bRunAsUserHasShell = Settings.m_bRunAsUserHasShell;
		Stage.m_FilesGenerator = CFileTransferSendDownloadFile::fs_TranslateGenerator<CAppManagerEnvironmentInterface::CStageFile>(fg_Move(SendFilesResult->m_FilesGenerator));
		Stage.m_FilesGenerator->f_SetSubscription(fg_Move(SendFilesResult->m_Subscription));

		auto TransferResultFuture = fg_Move(SendFilesResult->m_Result);

		// Recheck the connection after preparing the transfer because the agent can disconnect during that work.
		TCAsyncResult<CAppManagerEnvironmentInterface::CApplicationStageResult> StageResult;
		if (_pEnvironment->m_AgentInterface)
		{
			StageResult = co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StageApplicationFiles)
				(fg_Move(Stage))
				.f_Timeout(600.0, "Timed out starting to stage the application files in the environment (10 minutes)")
				.f_Wrap()
			;
		}
		else
			StageResult.f_SetException(DMibErrorInstance("The environment agent disconnected before the application files were staged"));

		if (!StageResult)
		{
			if (State.m_StageSend)
				co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

			co_await fg_Move(TransferResultFuture).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "The aborted application file transfer failed");

			co_return StageResult.f_GetException();
		}

		State.m_fStageFinish = fg_Move(StageResult->m_fFinish);

		auto TransferResult = co_await fg_Move(TransferResultFuture).f_Timeout(60.0 * 60.0, "Timed out transferring the application files into the environment (1 hour)").f_Wrap();

		if (State.m_StageSend)
			co_await fg_Move(State.m_StageSend).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");

		if (!TransferResult || State.f_CheckAbort())
		{
			if (!State.m_fStageFinish.f_IsEmpty())
				co_await fg_Move(State.m_fStageFinish).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor");

			if (auto pException = State.f_CheckAbort())
				co_return pException;

			co_return TransferResult.f_GetException();
		}

		if (State.m_fStageFinish.f_IsEmpty() || !State.m_fStageFinish.f_GetFunctor())
			co_return DMibErrorInstance("The application staging was aborted");

		// Finishing waits for both transfer and guest ownership assignment. Destroying the functor aborts a transfer that outlasts the wait.
		auto FinishResult = co_await State.m_fStageFinish().f_Timeout(60.0 * 60.0, "Timed out finishing the application stage in the environment (1 hour)").f_Wrap();

		if (!State.m_fStageFinish.f_IsEmpty())
			co_await fg_Move(State.m_fStageFinish).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor");

		if (!FinishResult)
			co_return FinishResult.f_GetException();

		State.m_AgentStageID = StageResult->m_StageID;

		// Give pre-update scripts the stage path inside the guest, where the scripts run.
		State.m_TempraryPath = StageResult->m_StageDirectory;

		// If the update ends after staging and before apply, discard the stage while the agent is reachable.
		{
			auto pEnvironment = _pEnvironment;
			CStr Name = State.m_pApplication->m_Name;
			CStr StageID = State.m_AgentStageID;
			State.m_AgentStageCleanup = g_ActorSubscription / [pEnvironment, Name, StageID]() -> TCFuture<void>
				{
					if (pEnvironment->m_bDeleted || !pEnvironment->m_AgentInterface)
						co_return {};

					co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_DiscardApplicationStage)
						(Name, StageID)
						.f_Timeout(120.0, "Timed out discarding the application stage")
						.f_Wrap()
						> fg_LogError("Malterlib/Cloud/AppManager", "Failed to discard the application stage in the environment")
					;

					co_return {};
				}
			;
		}

		if (State.m_TemporaryDirectoryCleanup)
			co_await State.m_TemporaryDirectoryCleanup->f_Destroy();
		if (State.m_DownloadDirectoryCleanup)
			co_await State.m_DownloadDirectoryCleanup->f_Destroy();
		State.m_DownloadDirectoryCleanup.f_Clear();
		State.m_TemporaryDirectoryCleanup.f_Clear();

		co_return {};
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

		TCAsyncResult<uint32> ExitStatus = co_await State.m_pApplication->f_Stop(EStopFlag_PreventLaunchUpdate).f_Wrap();

		NStr::CStr Error = fp_GetApplicationStopErrors(ExitStatus, State.m_pApplication->m_Name);

		if (!Error.f_IsEmpty())
			State.m_Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return DMibErrorInstance("Failed to exit old application, aborting update");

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

		// The pre-update script runs as the installed account while the staged files already belong to the new run-as account, as for updates
		// from a version manager. It prepares the installed version and must not rely on reading staged files of another account.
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

		if (State.m_pRemoteStorageEnvironment)
		{
			auto pEnvironment = State.m_pRemoteStorageEnvironment;

			++State.m_pApplication->m_nGuestWaits;
			auto EndGuestWait = g_OnScopeExit / [pApplication = State.m_pApplication]
				{
					--pApplication->m_nGuestWaits;
				}
			;

			co_await fp_EnsureEnvironmentStarted(pEnvironment);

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

			// Absent extra info has no JSON representation. The agent accepts an empty string, while invalid nested values still fail encoding.
			if (State.m_pVersionInfo && State.m_pVersionInfo->m_ExtraInfo.f_IsValid())
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode the extra info of the version");
				Apply.m_VersionExtraInfo = State.m_pVersionInfo->m_ExtraInfo.f_ToString(nullptr);
			}

			// Apply removes old files before moving new files in. A stop in that interval leaves incomplete files.
			++pEnvironment->m_nFileApplies;
			auto EndFileApply = g_OnScopeExit / [pEnvironment]
				{
					--pEnvironment->m_nFileApplies;
				}
			;

			co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ApplyApplicationFiles)
				(fg_Move(Apply))
				.f_Timeout(60.0 * 60.0, "Timed out applying the application files in the environment (1 hour)")
			;

			// A successful apply has moved the files and removed the staging directory, so no remote discard is needed.
			State.m_AgentStageCleanup.f_Clear();

			State.m_pApplication->m_Files = State.m_Files;

			co_return {};
		}

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			// A failed replacement leaves the entries it created untracked. They block only a later package that turns one of its directories
			// into a file.
			State.m_Files = co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [OutputDirectory = State.m_pApplication->f_GetDirectory(), TemporaryDirectory = State.m_TempraryPath, OldFiles = State.m_pApplication->m_Files, Files = State.m_Files]
					{
						return fg_AppManager_ReplaceApplicationFiles(OutputDirectory, TemporaryDirectory, OldFiles, Files);
					}
				)
			;

			// Record the installed paths in application state before changing owners so the next update can remove them even if the ownership
			// change fails.
			State.m_pApplication->m_Files = State.m_Files;

			State.m_pApplication->m_LowPortExecutablesToGrant = co_await
				(
					g_Dispatch(BlockingActorCheckout) /
					[
						OutputDirectory = State.m_pApplication->f_GetDirectory()
						, Files = State.m_Files
						, pApplication = State.m_pApplication
						, Settings = State.m_pNewSettings ? *State.m_pNewSettings : State.m_pApplication->m_Settings
						, VersionInfo = State.m_pApplication->m_LastTriedInstalledVersionInfo
						, pUniqueUserGroup = mp_pUniqueUserGroup
						, fOnInfo = State.m_fOnInfo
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
							)
						;
					}
				)
			;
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

		// The replacement files already have their new owners. Persist matching settings and version even if cancellation or notification fails.
		// Save outside the cancellation scope so deletion during the save cannot replace the notification result.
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

			// On cancellation, skip awaiting notification subscribers because shutdown is waiting for the update.
			if (auto pException = State.f_CheckAbort())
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

			// Version manager subscriptions can filter out a platform that was never installed before this local update. The resubscription
			// starts with a full resend, which lists the versions of agent distribution platforms. Like the resubscription after an add, the resend
			// holds the newest versions across all platforms, and a pending update it leaves out returns with the next version notification.
			if (mp_KnownPlatforms(State.m_pApplication->m_LastInstalledVersion.m_Platform).f_WasCreated())
				fp_VersionManagerResubscribeAll() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to resubscribe to version managers");

			// A wanted version that this update installed stays wanted until the next selection pass, as after a downloaded update, and that pass
			// rejects it as installed.
		}

		if (bSettingsChange)
			fp_SendAppChange_AddedOrChanged(*State.m_pApplication);

		// A failed save-stage notification or cancellation already set at this check keeps launch blocked across AppManager restarts, as when an
		// update stops before replacing its files. Later cancellation can still skip the post-update script.
		if (EventResult && !State.f_CheckAbort())
			State.m_pApplication->m_bPreventLaunch_Update = false;

		co_await fp_UpdateApplicationJson(State.m_pApplication);

		if (!EventResult)
			co_return EventResult.f_GetException();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_PostUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_PostUpdateScript, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		co_await fp_RunUpdateScript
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
		;
		co_return {};
	}

	TCFuture<bool> CAppManagerActor::fp_UpdateApplication_StartNewApp(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		State.m_fOnInfo("Launching updated application");
		State.m_pApplication->m_bJustUpdated = true;
		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_StartNewApp, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		CStr Message;
		CAppManagerInterface::EStatusSeverity Severity;

		State.m_pApplication->m_bPreventLaunch_DelayAfterFailure = false;

		bool bNeedsEncryption = false;
		if (!State.m_pApplication->f_DependenciesSatisfied(Message, Severity, bNeedsEncryption))
		{
			if (State.m_VersionID.f_IsValid())
				State.m_fOnInfo(fg_Format("Application was successfully updated to version {}. Launch skipped because of missing dependency: {}", State.m_VersionID, Message));
			else
				State.m_fOnInfo(fg_Format("Application was successfully updated. Launch skipped because of missing dependency: {}", Message));

			fp_SetAppLaunchStatus(State.m_pApplication, Message, Severity);

			State.m_pApplication->m_bAutoStart = true;

			co_return false;
		}

		CAppLaunchResult AppLaunchResult = co_await fp_LaunchApp(State.m_pApplication, false);

		if (!AppLaunchResult.m_StartupError.f_IsEmpty())
		{
			fp_RunUpdateScript
				(
					State.m_pApplication
					, EUpdateScript_OnError
					, "Error starting updated application: {}"_f << AppLaunchResult.m_StartupError
					, State.m_VersionID
					, State.m_pVersionInfo.f_Get()
					, State.m_LastInstalledVersion
					, State.m_LastInstalledVersionInfo
					, State.m_pStopwatch->f_GetTime()
					, false
				)
				> fg_LogError("Malterlib/Cloud/AppManager", "Error script failed")
			;
			if (!AppLaunchResult.m_bQuitManager)
				co_return DMibErrorInstance(AppLaunchResult.m_StartupError);
		}

		if (State.m_VersionID.f_IsValid())
			State.m_fOnInfo(fg_Format("Application was successfully updated to version {}", State.m_VersionID));
		else
			State.m_fOnInfo("Application was successfully updated");

		co_return AppLaunchResult.m_bQuitManager;
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_PostLaunch(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState)
	{
		auto &State = *_pState;

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_PostLaunch, {});

		if (auto pException = State.f_CheckAbort())
			co_return pException;

		TCAsyncResult<void> ScriptResult = co_await fp_RunUpdateScript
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

		if (!ScriptResult)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Post launch script failed: {}", ScriptResult.f_GetExceptionStr());

		co_await fp_OnUpdateEvent(_pState, EUpdateStage::EUpdateStage_Finished, {}).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed waiting for finished event");

		fp_RestartEnvironmentsForAgentApplication(_pState->m_pApplication->m_Name);

		co_return {};
	}

	void CAppManagerActor::fp_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName)
	{
		for (auto &pEnvironment : mp_Environments)
		{
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*pEnvironment);
			if (!pAgentApplication || pAgentApplication->m_Name != _ApplicationName)
				continue;

			if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
				continue;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting environment '{}' after update of agent application '{}'", pEnvironment->m_Name, _ApplicationName);

			fp_RestartEnvironmentWhenIdle(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart environment after agent application update");
		}
	}
}
