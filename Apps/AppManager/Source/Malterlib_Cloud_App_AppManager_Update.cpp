// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include <Mib/Encoding/JsonShortcuts>

namespace NMib::NCloud::NAppManager
{
	ch8 const *CAppManagerActor::fsp_UpdateTypeToStr(EDistributedAppUpdateType _UpdateType)
	{
		switch (_UpdateType)
		{
		case EDistributedAppUpdateType_Independent: return "independent";
		case EDistributedAppUpdateType_AllAtOnce: return "all at once";
		case EDistributedAppUpdateType_OneAtATime: return "one at a time";
		default:
			DNeverGetHere;
			return "unknown";
		}
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Update(NStr::CStr _Name, CApplicationUpdate _Update)
	{
		return m_pThis->fp_UpdateApplication
			(
				_Name
				, _Update
				, {}
				, {}
				, [_Name](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Update application '{}': {}", _Name, _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_CancelAllUpdates(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (pUpdate)
			{
				pUpdate->m_bCancel = true;

				// Dropping the finish functor aborts the guest receive. Aborting the send resolves the update's transfer wait, but a pending
				// stage request must still finish.
				if (!pUpdate->m_fStageFinish.f_IsEmpty())
					fg_Move(pUpdate->m_fStageFinish).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor");

				if (pUpdate->m_StageSend)
					fg_Move(pUpdate->m_StageSend).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");
			}
		}

		fp_OnAppUpdateInfoChange();

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_UpdateApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();

		CStr Package;
		CAppManagerInterface::CApplicationUpdate Update;
		Update.m_bBypassCoordination = true;

		CStrSecure RunAsUserPassword;
		if (auto *pValue = _Params.f_GetMember("RunAsUserPassword"))
			RunAsUserPassword = pValue->f_String();

		if (auto *pValue = _Params.f_GetMember("Package"))
		{
			Package = pValue->f_String();
			if (Package.f_IsEmpty())
				co_return DMibErrorInstance("You have to specify a package");
			Package = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(Package, mp_State.m_RootDirectory));

			Update.m_bUpdateSettings = _Params.f_GetMemberValue("UpdateSettings", true).f_Boolean();
		}
		else
		{
			Update.m_bDryRun = _Params["DryRun"].f_Boolean();
			Update.m_bUpdateSettings = _Params["UpdateSettings"].f_Boolean();

			CStr Version = _Params["Version"].f_String();
			if (auto *pValue = _Params.f_GetMember("VersionManagerPlatform"))
				Update.m_Platform = pValue->f_String();

			if (auto *pValue = _Params.f_GetMember("RequiredTags"))
			{
				TCSet<CStr> RequiredTags;
				for (auto &TagJson : pValue->f_Array())
					RequiredTags[TagJson.f_String()];
				Update.m_RequireTags = fg_Move(RequiredTags);
			}

			if (!Version.f_IsEmpty())
			{
				CStr ErrorStr;
				CVersionManager::CVersionID VersionID;
				if (!CVersionManager::fs_IsValidVersionIdentifier(Version, ErrorStr, &VersionID))
					co_return DMibErrorInstance(fg_Format("Invalid version ID format: {}", ErrorStr));
				Update.m_Version = VersionID;
			}
		}

		// The password is for the run-as user of the settings that the update applies, so it has no effect without them
		if (_Params.f_GetMember("RunAsUserPassword") && !Update.m_bUpdateSettings)
			co_return DMibErrorInstance("--run-as-user-password needs --update-settings, since the update keeps the settings of the application");

		auto Result = co_await fp_UpdateApplication
			(
				Name
				, Update
				, {}
				, Package
				, [=](CStr const &_Info)
				{
					*_pCommandLine += _Info + DMibNewLine;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Update application '{}': {}", Name, _Info);
				}
				, fg_GetCallingHostInfo()
				, true
				, fg_Move(RunAsUserPassword)
			)
			.f_Wrap()
		;

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	auto CAppManagerActor::fp_UpdateApplication
		(
			CStr _Name
			, CAppManagerInterface::CApplicationUpdate _Update
			, CVersionManager::CVersionInformation _VersionInfo
			, CStr _FromFileName
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CCallingHostInfo _CallingHostInfo
			, bool _bCheckPermissions
			, CStrSecure _RunAsUserPassword
			, bool _bAutomatic
		)
		-> TCFuture<void>
	{
		auto Auditor = f_Auditor();

		if (_bCheckPermissions)
		{
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

			Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationUpdate"}};
			Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

			auto HasPermissions = co_await
				(
					mp_Permissions.f_HasPermissions("Update application in AppManager", Permissions, _CallingHostInfo) % "Permission denied updating application" % Auditor
				)
			;

			if (!HasPermissions["Command"])
				co_return Auditor.f_AccessDenied("(Application update, command)", Permissions["Command"]);

			if (!HasPermissions["App"])
				co_return Auditor.f_AccessDenied("(Application update, app name)", Permissions["App"]);
		}

		auto pOldApplication = mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (fp_SetInProgressWithWait(pApplication, "UpdateApplication") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		// A refused update doesn't select or save a wanted version. The check below covers a shutdown that starts while the selection is saved.
		// The distributed app sets its flag before it prepares the distribution manager for shutdown, which can suspend before fp_StopApp sets
		// mp_bStoppingApp.
		if (mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		bool bDownloadVersion = true;
		bool bUpdateSettings = false;
		bool bDryRun = false;
		CStr Package;
		CStr Platform = pApplication->m_LastInstalledVersion.m_Platform;
		TCSet<CStr> RequiredTags;
		CAppManagerInterface::CVersionIDAndPlatform VersionID;
		CAppManagerInterface::CVersionInformation VersionInfo;

		if (!_FromFileName.f_IsEmpty())
		{
			bDownloadVersion = false;

			// Update permission covers trusted package settings, including the run-as account. Clearing the account keeps existing file owners,
			// as when changing settings directly.
			bUpdateSettings = _Update.m_bUpdateSettings;
		}
		else
		{
			bDryRun = _Update.m_bDryRun;
			bUpdateSettings = _Update.m_bUpdateSettings;
			if (_Update.m_Platform)
				Platform = *_Update.m_Platform;

			if (!CVersionManager::fs_IsValidPlatform(Platform))
				co_return Auditor.f_Exception("Invalid version platform format");

			// Agent distributions must match their named platform because environments of that platform run what the distribution installs.
			if (CStr AgentPlatform = pApplication->f_AgentDistributionPlatform(); !AgentPlatform.f_IsEmpty() && Platform != AgentPlatform)
				co_return Auditor.f_Exception("Application '{}' provides the agent for platform '{}' and cannot update to platform '{}'"_f << _Name << AgentPlatform << Platform);

			auto RequiredTags = pApplication->m_Settings.m_UpdateTags;
			auto AllowedBranches = pApplication->m_Settings.m_UpdateBranches;

			if (_Update.m_RequireTags)
			{
				for (auto &Tag : *_Update.m_RequireTags)
				{
					if (!CVersionManager::fs_IsValidTag(Tag))
						co_return Auditor.f_Exception(fg_Format("'{}' is not a valid tag", Tag));
				}
				RequiredTags = *_Update.m_RequireTags;
			}

			if (AllowedBranches.f_IsEmpty())
				AllowedBranches = fg_CreateSet(pApplication->m_LastInstalledVersion.m_VersionID.m_Branch);

			if (_Update.m_Version)
			{
				CStr ErrorStr;
				VersionID.m_Platform = Platform;
				if (!_Update.m_Version->f_IsValid())
					co_return Auditor.f_Exception(fg_Format("Invalid version: {}", *_Update.m_Version));
				VersionID.m_VersionID = *_Update.m_Version;
				VersionInfo = _VersionInfo;
			}
			else
			{
				CStr Error;
				bool bVersionsChanged = false;
				CVersionManager::CVersionIDAndPlatform NewestUnconditionalVersion;
				CVersionManager::CVersionInformation NewestUnconditionalVersionInfo;

				VersionID = fp_FindVersion
					(
						pApplication
						, RequiredTags
						, AllowedBranches
						, Platform
						, Error
						, EFindVersionFlag_RetryFailed
						, VersionInfo
						, NewestUnconditionalVersion
						, NewestUnconditionalVersionInfo
						, bVersionsChanged
					)
				;

				if (!VersionID.f_IsValid())
					co_return Auditor.f_Exception(Error);

				if (VersionID != pApplication->m_WantVersion || VersionInfo != pApplication->m_WantVersionInfo)
				{
					bVersionsChanged = true;
					pApplication->m_WantVersion = VersionID;
					pApplication->m_WantVersionInfo = VersionInfo;
				}

				if (bVersionsChanged)
				{
					pApplication->m_NewestUnconditionalVersion = NewestUnconditionalVersion;
					pApplication->m_NewestUnconditionalVersionInfo = NewestUnconditionalVersionInfo;

					fp_SendAppChange_AddedOrChanged(*pApplication);

					co_await fp_UpdateApplicationJson(pApplication);
				}
			}
		}

		if (VersionID.f_IsValid() && !VersionInfo.m_Time.f_IsValid())
		{
			if (pApplication->m_LastInstalledVersionFinished == VersionID)
				co_return Auditor.f_Exception("This version is already installed");
		}

		TCSharedPointer<NTime::CStopwatch> pStopwatch = fg_Construct(true);

		TCSharedPointerSupportWeak<CUpdateApplicationState> pState = fg_Construct();
		pState->m_pApplication = pApplication;
		pState->m_pRemoteStorageEnvironment = fp_ApplicationRemoteStorageEnvironment(*pApplication);
		pState->m_fOnInfo = fg_Move(_fOnInfo);
		pState->m_UniqueUpdateID = fg_RandomID();
		// Scripts use m_LastMigratedVersion as the previous version so a retry after file replacement still migrates from the last completed
		// migration.
		pState->m_LastInstalledVersion = pApplication->m_LastMigratedVersion;
		pState->m_LastInstalledVersionInfo = pApplication->m_LastMigratedVersionInfo;
		pState->m_VersionID = VersionID;
		pState->m_VersionTime = VersionInfo.m_Time;
		pState->m_VersionRetrySequence = VersionInfo.m_RetrySequence;
		pState->m_RequiredTags = RequiredTags;
		pState->m_bDryRun = bDryRun;
		pState->m_bBypassCoordination = _Update.m_bBypassCoordination;
		pState->m_bAutomatic = _bAutomatic;
		pState->m_Auditor = Auditor;
		pState->m_bUpdateSettings = bUpdateSettings;
		pState->m_RunAsUserPassword = fg_Move(_RunAsUserPassword);
		pState->m_pStopwatch = pStopwatch;
		pState->m_StartUpdateTime = NTime::CTime::fs_NowUTC();
		if (!bDownloadVersion)
			pState->m_SourcePath = _FromFileName;

		// Shutdown cancels the updates that run when it starts and doesn't wait for the notifications of later ones, so an update that is admitted
		// after it started could replace files that no one cancels.
		if (mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		mp_RunningUpdates[pState];

		auto RunningUpdatesScope = g_ActorSubscription / [this, pStateWeak = pState.f_Weak(), pApplication]() mutable -> TCFuture<void>
			{
				mp_RunningUpdates.f_Remove(pStateWeak);
				if (mp_RunningUpdates.f_IsEmpty() && !mp_CancelRunningUpdatesOnStopAppManagerPromise.f_IsSet())
					mp_CancelRunningUpdatesOnStopAppManagerPromise.f_SetResult();

				// Once the attempt leaves mp_RunningUpdates, its last tried version can appear in the failed-version field even without a
				// failure event.
				if (!pApplication->m_bDeleted)
					fp_SendAppChange_AddedOrChanged(*pApplication);

				co_return {};
			}
		;
		auto DestroyRunningState = co_await fg_AsyncDestroy(fg_Move(RunningUpdatesScope));

		pState->m_fOnInfo(fg_Format("Starting update with type '{}'", fsp_UpdateTypeToStr(pApplication->f_GetUpdateType(pState->m_bBypassCoordination))));

		auto Result = co_await fp_UpdateApplicationRunProcess(pState).f_Wrap();

		// The download and unpack directories that the cleanups delete are shared by the updates of the application, so the cleanups of an
		// update that ends early, as a deferred one, end before its in-progress scope lets the next update, like its retry, start.
		if (pState->m_TemporaryDirectoryCleanup)
			co_await pState->m_TemporaryDirectoryCleanup->f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to clean up the update unpack directory");
		if (pState->m_DownloadDirectoryCleanup)
			co_await pState->m_DownloadDirectoryCleanup->f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to clean up the update download directory");
		pState->m_DownloadDirectoryCleanup.f_Clear();
		pState->m_TemporaryDirectoryCleanup.f_Clear();

		if (Result)
		{
			Auditor.f_Info(fg_Format("Application '{}' updated successfully", pState->m_pApplication->m_Name));

			co_await fp_SyncNotifications(_Name);

			co_return {};
		}

		CStr Error = fsp_LimitErrorLogSize(Result.f_GetExceptionStr(), 0);

		if (Error.f_Find("AppManager stopped") >= 0 && pState->m_pApplication->m_UpdateStage <= EUpdateStage::EUpdateStage_SyncStart)
			co_return Auditor.f_Exception("Reschedule update after next restart");

		// A self update source whose files were replaced and migrated runs its self-update when AppManager starts again, and the replacement AppManager reports
		// the result of this attempt then
		if (pState->m_bReplacedSelfUpdateSource && mp_State.m_bStoppingApp && pApplication->m_bJustUpdated && !pApplication->m_bDeleted)
		{
			auto DeferResult = co_await fp_UpdateApplication_DeferSelfUpdateToNextStart(pState).f_Wrap();
			if (DeferResult)
			{
				pState->m_fOnInfo(fg_Format("The self update runs when the AppManager starts again: {}", Error));
				co_return Auditor.f_Exception("The self update runs when the AppManager starts again");
			}

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to record the deferred self update: {}", DeferResult.f_GetExceptionStr());
		}

		auto [EventResult, ScriptResult] = co_await
			(
				(
					fp_OnUpdateEvent(pState, EUpdateStage::EUpdateStage_Failed, Error)
					+ self / [=, this, bUnencrypted = pState->m_bUnencrypted, bDeferred = pState->m_bRefusedBeforeStop]() -> TCFuture<void>
					{
						// A deferred update changed nothing for the application to handle, and the error script would start the environment that
						// refused the update, also during the delay after a failed start that holds automatic starts
						if (!pApplication->m_bDeleted && bUnencrypted && !bDeferred)
						{
							auto ScriptResult = co_await fp_RunUpdateScript
								(
									pApplication
									, EUpdateScript_OnError
									, Error
									, pState->m_VersionID
									, pState->m_pVersionInfo.f_Get()
									, pState->m_LastInstalledVersion
									, pState->m_LastInstalledVersionInfo
									, pStopwatch->f_GetTime()
									, true
								)
								.f_Wrap()
							;
							if (!ScriptResult)
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Error script failed: {}", ScriptResult.f_GetExceptionStr());
						}
						else
						{
							DMibLogWithCategory
								(
									Malterlib/Cloud/AppManager
									, Info
									, "Skipped error script: bDeleted {}   bUnencrypted {}   bDeferred {}"
									, pApplication->m_bDeleted
									, bUnencrypted
									, bDeferred
								)
							;
						}

						co_return {};
					}
				)
				.f_Wrap()
			)
		;

		fg_Move(EventResult) > fg_LogError("Malterlib/Cloud/AppManager", "Error sending failed event notification");
		fg_Move(ScriptResult) > fg_LogError("Malterlib/Cloud/AppManager", "Error running error script");

		co_return Auditor.f_Exception(Error);
	}

	TCFuture<void> CAppManagerActor::fp_CancelAllApplicationUpdatesOnStopAppManager()
	{
		if (mp_RunningUpdates.f_IsEmpty())
			co_return {};

		bool bNeedCancel = false;

		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (pUpdate)
			{
				pUpdate->m_bCancelOnAppManagerStop = true;
				bNeedCancel = true;

				// Dropping the finish functor aborts the receive and aborting the send releases the transfer wait. A stage request still holds
				// up the stop until it replies or times out.
				if (!pUpdate->m_fStageFinish.f_IsEmpty())
					fg_Move(pUpdate->m_fStageFinish).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor");

				if (pUpdate->m_StageSend)
					fg_Move(pUpdate->m_StageSend).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");
			}
		}

		TCPromiseFuturePair<void> Promise;
		if (bNeedCancel)
			mp_CancelRunningUpdatesOnStopAppManagerPromise = fg_Move(Promise.m_Promise);
		else
		{
			Promise.m_Promise.f_SetResult();
			Promise.m_Promise.f_ClearResultSet();
		}

		fp_OnAppUpdateInfoChange();

		co_return co_await fg_Move(Promise.m_Future);
	}
}
