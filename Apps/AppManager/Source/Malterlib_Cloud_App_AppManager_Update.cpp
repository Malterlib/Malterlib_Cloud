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
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		// The command affects every application, so access to a single one is not enough
		TCMap<CStr, TCVector<CPermissionQuery>> Permissions;
		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationUpdate"}};
		Permissions["App"] = {{"AppManager/AppAll"}};

		auto HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Cancel all updates in AppManager", Permissions, CallingHostInfo) % "Permission denied cancelling all updates" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Cancel all updates, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Cancel all updates, all applications)", Permissions["App"]);

		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (pUpdate)
			{
				pUpdate->m_bCancel = true;

				pUpdate->f_AbortStageTransfer();
			}
		}

		fp_OnAppUpdateInfoChange();

		Auditor.f_Info("Requested cancellation of all updates");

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

		if (_Params.f_GetMember("RunAsUserPassword") && !Update.m_bUpdateSettings)
			co_return DMibErrorInstance("--run-as-user-password requires package settings to be applied with --update-settings");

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

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_CheckPermissions(CStr _Name, CCallingHostInfo _CallingHostInfo, CDistributedAppAuditor _Auditor)
	{
		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationUpdate"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		auto HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Update application in AppManager", Permissions, _CallingHostInfo) % "Permission denied updating application" % _Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return _Auditor.f_AccessDenied("(Application update, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return _Auditor.f_AccessDenied("(Application update, app name)", Permissions["App"]);

		co_return {};
	}

	auto CAppManagerActor::fp_UpdateApplication_SelectVersion
		(
			TCSharedPointer<CApplication> _pApplication
			, CAppManagerInterface::CApplicationUpdate _Update
			, CVersionManager::CVersionInformation _VersionInfo
			, CDistributedAppAuditor _Auditor
		)
		-> TCFuture<CSelectedUpdateVersion>
	{
		CSelectedUpdateVersion Version;

		CStr Platform = _pApplication->m_LastInstalledVersion.m_Platform;
		if (_Update.m_Platform)
			Platform = *_Update.m_Platform;

		if (!CVersionManager::fs_IsValidPlatform(Platform))
			co_return _Auditor.f_Exception("Invalid version platform format");

		// Reject platform changes because the application supplies executables for the platform named by its distribution.
		if (CStr AgentPlatform = _pApplication->f_AgentDistributionPlatform(); !AgentPlatform.f_IsEmpty() && Platform != AgentPlatform)
		{
			co_return _Auditor.f_Exception
				(
					"Application '{}' provides the agent for platform '{}' and cannot update to platform '{}'"_f << _pApplication->m_Name << AgentPlatform << Platform
				)
			;
		}

		auto RequiredTags = _pApplication->m_Settings.m_UpdateTags;
		auto AllowedBranches = _pApplication->m_Settings.m_UpdateBranches;

		if (_Update.m_RequireTags)
		{
			for (auto &Tag : *_Update.m_RequireTags)
			{
				if (!CVersionManager::fs_IsValidTag(Tag))
					co_return _Auditor.f_Exception(fg_Format("'{}' is not a valid tag", Tag));
			}
			RequiredTags = *_Update.m_RequireTags;
		}

		if (AllowedBranches.f_IsEmpty())
			AllowedBranches = fg_CreateSet(_pApplication->m_LastInstalledVersion.m_VersionID.m_Branch);

		if (_Update.m_Version)
		{
			Version.m_VersionID.m_Platform = Platform;
			if (!_Update.m_Version->f_IsValid())
				co_return _Auditor.f_Exception(fg_Format("Invalid version: {}", *_Update.m_Version));
			Version.m_VersionID.m_VersionID = *_Update.m_Version;
			Version.m_VersionInfo = _VersionInfo;
		}
		else
		{
			CStr Error;
			bool bVersionsChanged = false;
			CVersionManager::CVersionIDAndPlatform NewestUnconditionalVersion;
			CVersionManager::CVersionInformation NewestUnconditionalVersionInfo;

			Version.m_VersionID = fp_FindVersion
				(
					_pApplication
					, RequiredTags
					, AllowedBranches
					, Platform
					, Error
					, EFindVersionFlag_RetryFailed
					, Version.m_VersionInfo
					, NewestUnconditionalVersion
					, NewestUnconditionalVersionInfo
					, bVersionsChanged
				)
			;

			if (!Version.m_VersionID.f_IsValid())
				co_return _Auditor.f_Exception(Error);

			if (Version.m_VersionID != _pApplication->m_WantVersion || Version.m_VersionInfo != _pApplication->m_WantVersionInfo)
			{
				bVersionsChanged = true;
				_pApplication->m_WantVersion = Version.m_VersionID;
				_pApplication->m_WantVersionInfo = Version.m_VersionInfo;
			}

			if (bVersionsChanged)
			{
				_pApplication->m_NewestUnconditionalVersion = NewestUnconditionalVersion;
				_pApplication->m_NewestUnconditionalVersionInfo = NewestUnconditionalVersionInfo;

				fp_SendAppChange_AddedOrChanged(*_pApplication);

				co_await fp_UpdateApplicationJson(_pApplication);
			}
		}

		co_return fg_Move(Version);
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplication_RunErrorScript(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, CStr _Error)
	{
		auto &State = *_pState;

		// Refuse to start a script once removal can close the encrypted storage that script would keep busy, or against the storage of another parent.
		if (State.m_pApplication->f_IsRemoving() || State.f_IsParentReplaced())
			co_return {};

		// Skip the error script for a deferred update because the script path can request an environment start.
		if (!State.m_pApplication->m_bDeleted && !State.m_pApplication->m_bForceRemoving && State.m_bUnencrypted && !State.m_bRefusedBeforeStop)
		{
			auto ScriptResult = co_await fp_RunUpdateScript
				(
					State.m_pApplication
					, EUpdateScript_OnError
					, State.m_ErrorScriptParameter.f_IsEmpty() ? _Error : State.m_ErrorScriptParameter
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
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Error script failed: {}", ScriptResult.f_GetExceptionStr());
		}
		else
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Skipped error script: bDeleted {}   bUnencrypted {}   bDeferred {}"
					, State.m_pApplication->m_bDeleted
					, State.m_bUnencrypted
					, State.m_bRefusedBeforeStop
				)
			;
		}

		co_return {};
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
			co_await fp_UpdateApplication_CheckPermissions(_Name, _CallingHostInfo, Auditor);

		auto pOldApplication = mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (fp_SetInProgressWithWait(pApplication, "UpdateApplication") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		if (mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		CSelectedUpdateVersion Version;
		if (_FromFileName.f_IsEmpty())
			Version = co_await fp_UpdateApplication_SelectVersion(pApplication, _Update, _VersionInfo, Auditor);

		if (Version.m_VersionID.f_IsValid() && !Version.m_VersionInfo.m_Time.f_IsValid())
		{
			if (pApplication->m_LastInstalledVersionFinished == Version.m_VersionID)
				co_return Auditor.f_Exception("This version is already installed");
		}

		TCSharedPointerSupportWeak<CUpdateApplicationState> pState = fg_Construct();
		pState->m_pApplication = pApplication;
		pState->m_nLaunchDependencyRemovals = pApplication->m_nDependencyRemovals - pApplication->m_nForcedRemovals; // A running removal counts as a new one
		if (pApplication->m_pParentApplication)
			pState->m_pInitialParent = fg_Explicit(pApplication->m_pParentApplication);
		pState->m_pRemoteStorageEnvironment = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplication);
		pState->m_fOnInfo = fg_Move(_fOnInfo);
		pState->m_UniqueUpdateID = fg_RandomID();
		// Use the last migrated version in scripts so a retry after file replacement still migrates from the last successful migration.
		pState->m_LastInstalledVersion = pApplication->m_LastMigratedVersion;
		pState->m_LastInstalledVersionInfo = pApplication->m_LastMigratedVersionInfo;
		pState->m_VersionID = Version.m_VersionID;
		pState->m_VersionTime = Version.m_VersionInfo.m_Time;
		pState->m_VersionRetrySequence = Version.m_VersionInfo.m_RetrySequence;
		pState->m_bDryRun = _FromFileName.f_IsEmpty() && _Update.m_bDryRun;
		pState->m_bBypassCoordination = _Update.m_bBypassCoordination;
		pState->m_bAutomatic = _bAutomatic;
		pState->m_Auditor = Auditor;
		pState->m_bUpdateSettings = _Update.m_bUpdateSettings;
		pState->m_RunAsUserPassword = fg_Move(_RunAsUserPassword);
		pState->m_pStopwatch = fg_Construct(true);
		pState->m_StartUpdateTime = NTime::CTime::fs_NowUTC();
		pState->m_SourcePath = _FromFileName;

		if (mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		pApplication->m_FailedDownload.f_Clear();
		mp_RunningUpdates[pState];

		auto RunningUpdatesScope = g_ActorSubscription / [this, pStateWeak = pState.f_Weak(), pApplication]() mutable -> TCFuture<void>
			{
				mp_RunningUpdates.f_Remove(pStateWeak);
				if (mp_RunningUpdates.f_IsEmpty() && !mp_CancelRunningUpdatesOnStopAppManagerPromise.f_IsSet())
					mp_CancelRunningUpdatesOnStopAppManagerPromise.f_SetResult();

				fp_SendAppChange_AddedOrChanged(*pApplication);

				co_return {};
			}
		;
		auto DestroyRunningState = co_await fg_AsyncDestroy(fg_Move(RunningUpdatesScope));

		pState->m_fOnInfo(fg_Format("Starting update with type '{}'", fsp_UpdateTypeToStr(pApplication->f_GetUpdateType(pState->m_bBypassCoordination))));

		auto EndRebootHold = g_OnScopeExit / [pApplication]
			{
				pApplication->m_bUpdateHoldsReboot = false;
			}
		;

		bool bPreventedLaunch = pApplication->m_bPreventLaunch_Update;

		auto Result = co_await fp_UpdateApplicationRunProcess(pState).f_Wrap();

		bool bParentRemoved = pApplication->f_IsParentRemoved();
		bool bUnchangedWithoutParent = (bParentRemoved || pState->f_IsParentReplaced()) && !pState->m_bPreUpdateScriptStarted && !pState->m_bReplacingFiles;

		// Try the version again after a shutdown, a reboot or the removal of the parent that ended the update before it changed anything. An unrelated failure at that
		// moment is tried once more too.
		if
		(
			!Result
			&& !pState->m_bCancel
			&&
			(
				bUnchangedWithoutParent
				||
				(
					pApplication->m_UpdateStage <= EUpdateStage::EUpdateStage_StopOldApp
					&& !pApplication->m_bUpdateHoldsReboot
					&& (mp_State.m_bStoppingApp || pState->m_bCancelOnAppManagerStop || mp_bRebooting)
				)
			)
		)
		{
			pState->m_bRefusedBeforeStop = true;

			// The installed version can start again with its parent, also when the new version is no longer available then
			if (bUnchangedWithoutParent)
			{
				pApplication->m_bPreventLaunch_Update = bPreventedLaunch;
				pApplication->m_bAutoStart = true;
				co_await fp_UpdateApplicationJson(pApplication).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save that an application can be launched again");
			}
		}

		// Await staging cleanup before releasing the application operation. A retry can reuse these roots as soon as the operation ends.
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

		auto [EventResult, ScriptResult] = co_await ((fp_OnUpdateEvent(pState, EUpdateStage::EUpdateStage_Failed, Error) + fp_UpdateApplication_RunErrorScript(pState, Error)).f_Wrap());

		fg_Move(EventResult) > fg_LogError("Malterlib/Cloud/AppManager", "Error sending failed event notification");

		// The update is tried again when the parent is added again and must not count as failed for other local applications then
		if (bUnchangedWithoutParent && pState->m_bRefusedBeforeStop)
		{
			pApplication->m_WantUpdateStage = EUpdateStage::EUpdateStage_None;
			fp_OnAppUpdateInfoChange(pApplication);
		}

		fg_Move(ScriptResult) > fg_LogError("Malterlib/Cloud/AppManager", "Error running error script");

		// Start the pause after the error script, which can take longer than the pause
		if (pApplication->m_FailedDownload)
		{
			fg_OneshotTimer
				(
					10.0
					, [pApplication, iFailedDownload = pApplication->m_iFailedDownload]() -> TCFuture<void>
					{
						if (pApplication->m_iFailedDownload == iFailedDownload)
							pApplication->m_FailedDownload.f_Clear();

						co_return {};
					}
				)
			;
		}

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

				pUpdate->f_AbortStageTransfer();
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
