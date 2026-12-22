// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_VersionIsNewer
		(
			CVersionManager::CVersionIDAndPlatform const &_LeftVersion
			, CVersionManager::CVersionInformation const &_LeftVersionInfo
			, CVersionManager::CVersionIDAndPlatform const &_RightVersion
			, CVersionManager::CVersionInformation const &_RightVersionInfo
			, TCSet<CStr> const &_RequiredTags
			, TCSet<CStr> const &_AllowedBranches
		)
		-> bool
	{
		if (!_AllowedBranches.f_IsEmpty() && !_AllowedBranches.f_FindEqual(_LeftVersion.m_VersionID.m_Branch))
		{
			bool bBranchAllowed = false;
			for (auto &AllowedBranch : _AllowedBranches)
			{
				if (NStr::fg_StrMatchWildcard(_LeftVersion.m_VersionID.m_Branch.f_GetStr(), AllowedBranch.f_GetStr()) == EMatchWildcardResult_WholeStringMatchedAndPatternExhausted)
				{
					bBranchAllowed = true;
					break;
				}
			}
			if (!bBranchAllowed)
				return false;
		}

		bool bFoundAllTags = true;
		for (auto &RequiredTag : _RequiredTags)
		{
			if (!_LeftVersionInfo.m_Tags.f_FindEqual(RequiredTag))
			{
				bFoundAllTags = false;
				break;
			}
		}
		if (!bFoundAllTags)
			return false;

		if (!_LeftVersion.f_IsValid())
			return false;

		if (!_RightVersion.f_IsValid())
			return true;

		if
		(
			_LeftVersion.m_VersionID.m_Branch == _RightVersion.m_VersionID.m_Branch
			&& (_LeftVersion < _RightVersion || (_LeftVersion == _RightVersion && _LeftVersionInfo.m_Time == _RightVersionInfo.m_Time))
		)
		{
			return false;
		}

		bool bHigherOnSameBranch = _LeftVersion.m_VersionID.m_Branch == _RightVersion.m_VersionID.m_Branch && _LeftVersion.m_VersionID > _RightVersion.m_VersionID;

		if (!bHigherOnSameBranch && _LeftVersionInfo.m_Time < _RightVersionInfo.m_Time)
			return false;

		return true;
	}

	namespace
	{
		auto fg_MatchesBranchesAndTags
			(
				CVersionManager::CVersionIDAndPlatform const &_VersionID
				, CVersionManager::CVersionInformation const &_VersionInfo
				, TCSet<CStr> const &_AllowedBranches
				, TCSet<CStr> const &_RequiredTags
			)
			-> bool
		{
			if (!_AllowedBranches.f_IsEmpty() && !_AllowedBranches.f_FindEqual(_VersionID.m_VersionID.m_Branch))
			{
				bool bBranchAllowed = false;
				for (auto &AllowedBranch : _AllowedBranches)
				{
					if (NStr::fg_StrMatchWildcard(_VersionID.m_VersionID.m_Branch.f_GetStr(), AllowedBranch.f_GetStr()) == EMatchWildcardResult_WholeStringMatchedAndPatternExhausted)
					{
						bBranchAllowed = true;
						break;
					}
				}
				if (!bBranchAllowed)
					return false;
			}

			for (auto &RequiredTag : _RequiredTags)
			{
				if (!_VersionInfo.m_Tags.f_FindEqual(RequiredTag))
					return false;
			}

			return true;
		}

		CStr fg_NoVersionFoundError(bool _bForAdd, bool _bRequiredTags, bool _bAllowedBranches)
		{
			if (!_bForAdd)
			{
				if (_bRequiredTags)
					return "No version with the required tags and in the same branch as the currently installed version was found";

				return "No version in the same branch as the currently installed version was found";
			}

			CStr Error = _bRequiredTags ? "No version with the required tags found for application" : "No version found for application";
			if (_bAllowedBranches)
				Error += " in the allowed branches";

			return Error;
		}
	}

	auto CAppManagerActor::fp_FindVersion
		(
			TCSharedPointer<CApplication> const &_pApplication
			, TCSet<CStr> const &_RequiredTags
			, TCSet<CStr> const &_AllowedBranches
			, CStr const &_Platform
			, CStr &o_Error
			, EFindVersionFlag _Flags
			, CVersionManager::CVersionInformation &o_VersionInfo
			, CVersionManager::CVersionIDAndPlatform &o_NewestUnconditionalVersion
			, CVersionManager::CVersionInformation &o_NewestUnconditionalVersionInfo
			, bool &o_bNewestUnconditionalVersionChanged
		)
		-> CVersionManager::CVersionIDAndPlatform
	{
		auto *pVersionManagerApp = mp_VersionManagerApplications.f_FindEqual(_pApplication->m_Settings.m_VersionManagerApplication);
		if (!pVersionManagerApp)
		{
			o_Error = fg_Format("No connected version managers provides versions for: {}", _pApplication->m_Settings.m_VersionManagerApplication);
			return {};
		}
		decltype(pVersionManagerApp->m_VersionsByTime.f_GetIterator()) iVersion;
		auto &CurrentVersionID = _pApplication->m_LastInstalledVersion;
		auto &CurrentVersionInfo = _pApplication->m_LastInstalledVersionInfo;
		auto &LastFailedInstalledVersionFailureStage = _pApplication->m_LastFailedInstalledVersionFailureStage;

		bool bSetUnconditional = false;
		o_bNewestUnconditionalVersionChanged = false;

		CVersionManager::CVersionIDAndPlatform VersionID;
		for (iVersion.f_StartBackward(pVersionManagerApp->m_VersionsByTime); iVersion; --iVersion)
		{
			auto &RemoteVersion = *iVersion;

			if (RemoteVersion.f_GetVersionID().m_Platform != _Platform)
				continue;

			if (!bSetUnconditional)
			{
				bSetUnconditional = true;
				if (RemoteVersion.f_GetVersionID() != o_NewestUnconditionalVersion || RemoteVersion.m_VersionInfo != o_NewestUnconditionalVersionInfo)
				{
					o_NewestUnconditionalVersion = RemoteVersion.f_GetVersionID();
					o_NewestUnconditionalVersionInfo = RemoteVersion.m_VersionInfo;
					o_bNewestUnconditionalVersionChanged = true;
				}
			}

			if (!fg_MatchesBranchesAndTags(RemoteVersion.f_GetVersionID(), RemoteVersion.m_VersionInfo, _AllowedBranches, _RequiredTags))
				continue;

			VersionID = RemoteVersion.f_GetVersionID();
			o_VersionInfo = RemoteVersion.m_VersionInfo;
			break;
		}

		if (!VersionID.f_IsValid())
		{
			o_Error = fg_NoVersionFoundError((_Flags & EFindVersionFlag_ForAdd) != 0, !_RequiredTags.f_IsEmpty(), !_AllowedBranches.f_IsEmpty());
			return {};
		}

		if (_Flags & EFindVersionFlag_ForAdd)
			return VersionID;

		// File replacement updates the installed build before the update finishes. Allow the same build to be selected again until it
		// finishes.
		bool bCurrentFinished = _pApplication->m_LastInstalledVersionFinished == CurrentVersionID && _pApplication->m_LastInstalledVersionInfoFinished.m_Time == CurrentVersionInfo.m_Time;

		// Copying a local package can reset its file times. A higher version ID on the installed branch can therefore have an earlier timestamp.
		auto fIsHigherOnSameBranch = [&](CVersionManager::CVersionIDAndPlatform const &_VersionID)
			{
				return _VersionID.m_VersionID.m_Branch == CurrentVersionID.m_VersionID.m_Branch && _VersionID.m_VersionID > CurrentVersionID.m_VersionID;
			}
		;

		CStr NotNewerError;
		if
		(
			VersionID.m_VersionID.m_Branch == CurrentVersionID.m_VersionID.m_Branch
			&& (VersionID < CurrentVersionID || (VersionID == CurrentVersionID && o_VersionInfo.m_Time == CurrentVersionInfo.m_Time && bCurrentFinished))
		)
		{
			if (_RequiredTags.f_IsEmpty())
				NotNewerError = "No newer version in the same branch as the currently installed version was found";
			else
				NotNewerError = "No newer version with the required tags and in the same branch as the currently installed version was found";
		}
		else if (CurrentVersionID.f_IsValid() && !fIsHigherOnSameBranch(VersionID) && o_VersionInfo.m_Time < CurrentVersionInfo.m_Time)
			NotNewerError = fg_Format("The selected version {} was older than the currently installed version", VersionID);

		if (!NotNewerError.f_IsEmpty())
		{
			// Scan older cached offers for a higher ID on the installed branch, an eligible rebuild or the unfinished installed build. The
			// fallback stays on the installed branch, and the installed build matches only on the installed platform.
			auto fIsEligibleInstalledID = [&](CVersionManager::CVersionIDAndPlatform const &_VersionID, CVersionManager::CVersionInformation const &_VersionInfo)
				{
					if (_VersionID != CurrentVersionID)
						return false;

					if (_VersionInfo.m_Time == CurrentVersionInfo.m_Time)
						return !bCurrentFinished;

					return _VersionInfo.m_Time > CurrentVersionInfo.m_Time;
				}
			;

			VersionID = {};
			for (--iVersion; iVersion; --iVersion)
			{
				auto &RemoteVersion = *iVersion;

				if (RemoteVersion.f_GetVersionID().m_Platform != _Platform)
					continue;

				if (!fIsHigherOnSameBranch(RemoteVersion.f_GetVersionID()) && !fIsEligibleInstalledID(RemoteVersion.f_GetVersionID(), RemoteVersion.m_VersionInfo))
					continue;

				if (!fg_MatchesBranchesAndTags(RemoteVersion.f_GetVersionID(), RemoteVersion.m_VersionInfo, _AllowedBranches, _RequiredTags))
					continue;

				VersionID = RemoteVersion.f_GetVersionID();
				o_VersionInfo = RemoteVersion.m_VersionInfo;
				break;
			}

			if (!VersionID.f_IsValid())
			{
				o_Error = fg_Move(NotNewerError);
				return {};
			}
		}

		o_VersionInfo.m_RetrySequence = fsp_HighestOfferedRetrySequence(*pVersionManagerApp, VersionID, o_VersionInfo.m_Time);

		// A recorded failure after download blocks automatic retries of that build unless its retry sequence increases. A failed manual
		// download or an interrupted retry can leave the earlier failure in effect.
		if
		(
			!(_Flags & EFindVersionFlag_RetryFailed)
			&& _pApplication->m_LastTriedInstalledVersion.f_IsValid()
			&& VersionID == _pApplication->m_LastTriedInstalledVersion
			&& o_VersionInfo.m_Time == _pApplication->m_LastTriedInstalledVersionInfo.m_Time
			&& o_VersionInfo.m_RetrySequence <= _pApplication->m_LastTriedInstalledVersionInfo.m_RetrySequence // A mirror can offer a lower one
			&& LastFailedInstalledVersionFailureStage > EUpdateStage::EUpdateStage_DownloadVersion
		)
		{
			o_Error = "Already tried and failed to install this version";
			return {};
		}

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Debug
				, "Found new version for '{}': \n"
				"   New version    : {} - {}\n"
				"   Current version: {} - {}"
				, _pApplication->m_Name
				, VersionID
				, o_VersionInfo.m_Time
				, CurrentVersionID
				, CurrentVersionInfo.m_Time
			)
		;

		return VersionID;
	}

	// The checks for pending updates after each operation don't retry a download that just failed, since they follow each other without a pause.
	// A version manager that offers a version is always asked, as it can have been unavailable a moment ago.
	void CAppManagerActor::fp_AutoUpdate_Update(bool _bRetryFailedDownloads)
	{
		if (mp_bPendingSelfUpdateInProgress || mp_State.m_bStoppingApp)
			return;

		bool bReschedule = false;
		for (auto &pApplication : mp_Applications)
		{
			CStr Error;
			auto AllowedBranches = pApplication->m_Settings.m_UpdateBranches;
			if (AllowedBranches.f_IsEmpty())
				AllowedBranches = fg_CreateSet(pApplication->m_LastInstalledVersion.m_VersionID.m_Branch);

			CVersionManager::CVersionInformation VersionInfo;
			bool bVersionsChanged = false;
			auto VersionID = fp_FindVersion
				(
					pApplication
					, pApplication->m_Settings.m_UpdateTags
					, AllowedBranches
					, pApplication->m_LastInstalledVersion.m_Platform
					, Error
					, EFindVersionFlag_None
					, VersionInfo
					, pApplication->m_NewestUnconditionalVersion
					, pApplication->m_NewestUnconditionalVersionInfo
					, bVersionsChanged
				)
			;

			if (VersionID != pApplication->m_WantVersion || VersionInfo != pApplication->m_WantVersionInfo)
			{
				bVersionsChanged = true;
				pApplication->m_WantVersion = VersionID;
				pApplication->m_WantVersionInfo = VersionInfo;
			}

			if (bVersionsChanged)
			{
				fp_SendAppChange_AddedOrChanged(*pApplication);
				fp_UpdateApplicationJson(pApplication).f_DiscardResult();
			}

			if (!pApplication->m_Settings.m_bAutoUpdate)
				continue;

			if (!VersionID.f_IsValid())
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "No new version found for '{}': {}", pApplication->m_Name, Error);
				continue;
			}

			// Remember the retry until the update starts, since the application can be busy now
			if (_bRetryFailedDownloads)
				pApplication->m_bRetryFailedDownload = true;

			// Without a request for another check, since two failing downloads would then repeat each other forever
			if
			(
				!pApplication->m_bRetryFailedDownload
				&& pApplication->m_FailedDownload
				&& *pApplication->m_FailedDownload == fg_Tuple(VersionID, VersionInfo.m_Time, VersionInfo.m_RetrySequence)
			)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "The download just failed, skip '{}'", pApplication->m_Name);
				continue;
			}

			if (pApplication->f_IsInProgress())
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "In progress, reschedule '{}': {}", pApplication->m_Name, pApplication->f_InProgressDescription());
				bReschedule = true;
				continue;
			}

			// An update of a child fails until its parent is added again, which checks the pending updates
			if (pApplication->f_IsRemoving())
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "It or its parent is removed, reschedule '{}'", pApplication->m_Name);
				bReschedule = true;
				continue;
			}

			// Defer updates that would start an environment before its settings batch has finished stopping the other environments.
			if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
			{
				auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment);
				if (pEnvironment && mp_pEnvironmentManager->f_EnvironmentWaitsForSettingsRestart(*pEnvironment))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Waiting for the settings restart of its environment, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}
			}

			if (fp_RebootRefusesUpdate(*pApplication))
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "The host is about to reboot, reschedule '{}'", pApplication->m_Name);
				bReschedule = true;
				continue;
			}

			if (auto pEnvironment = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplication))
			{
				// Defer automatic updates when the environment is manually stopped or parent encryption is unavailable. Dependency
				// processing retries them after the state changes.
				CStr StorageError;
				CAppManagerInterface::EStatusSeverity StorageSeverity;
				if (pEnvironment->m_bStoppedManually || !mp_pEnvironmentManager->f_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Its environment is stopped or its storage is closed, skip '{}'", pApplication->m_Name);
					continue;
				}

				// An environment that refuses file applies would refuse the update before it stops the application, and staging refuses an
				// environment whose window session has no agent yet, which would hold the version. The restart or stop that refuses them ends
				// with a dependency pass, and the agent of a window session runs the check when it connects, as does the end of a window
				// session whose agent never connected.
				if (pEnvironment->f_RefusesFileApplies() || (pEnvironment->m_bWindowOpen && !pEnvironment->m_AgentInterface))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Its environment refuses file applies, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}

				bool bStartsEnvironment = !pEnvironment->m_bStarting && (!pEnvironment->f_IsStarted() || pEnvironment->m_bStopping || pEnvironment->m_nStopsWaitingForStart);
				if ((bStartsEnvironment && pEnvironment->m_nAutoStartDelays) || (pEnvironment->m_bLastStartFailed && !pApplication->m_bRetryFailedDownload))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "The last start of its environment failed, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}
			}

			pApplication->m_bRetryFailedDownload = false;

			CAppManagerInterface::CApplicationUpdate Update;
			Update.m_Version = VersionID.m_VersionID;
			Update.m_Platform = pApplication->m_LastInstalledVersion.m_Platform;

			auto CallingHostInfoScope = fp_PopulateCurrentHostInfoIfMissing("AutoUpdate");

			fp_UpdateApplication
				(
					pApplication->m_Name
					, Update
					, VersionInfo
					, {}
					, [Name = pApplication->m_Name](CStr const &_Info)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Auto update application '{}': {}", Name, _Info);
					}
					, fg_GetCallingHostInfo()
					, false
					, {}
					, true
				)
				> [](TCAsyncResult<> &&_Results) mutable
				{
					if (!_Results)
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Auto update of application failed. {}", _Results.f_GetExceptionStr());
				}
			;
		}
		mp_bPendingAutoUpdate = bReschedule;
	}
}
