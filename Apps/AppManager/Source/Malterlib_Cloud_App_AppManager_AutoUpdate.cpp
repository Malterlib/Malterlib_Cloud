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

		// An absent version, like the tried version of an application that no update has tried, isn't newer than any.
		if (!_LeftVersion.f_IsValid())
			return false;

		// An earlier AppManager could install an application without a version, from a package without version info.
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

		// Match the version ordering in fp_FindVersion so the reported failure is relevant to the available update. Recorded versions have a
		// valid time: startup gives a version that an earlier AppManager recorded without one the earliest time.
		bool bHigherOnSameBranch = _LeftVersion.m_VersionID.m_Branch == _RightVersion.m_VersionID.m_Branch && _LeftVersion.m_VersionID > _RightVersion.m_VersionID;

		if (!bHigherOnSameBranch && _LeftVersionInfo.m_Time < _RightVersionInfo.m_Time)
			return false;

		return true;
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

		auto fMatchesBranchesAndTags = [&](CVersionManager::CVersionIDAndPlatform const &_VersionID, CVersionManager::CVersionInformation const &_VersionInfo)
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
		;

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

			if (!fMatchesBranchesAndTags(RemoteVersion.f_GetVersionID(), RemoteVersion.m_VersionInfo))
				continue;

			VersionID = RemoteVersion.f_GetVersionID();
			o_VersionInfo = RemoteVersion.m_VersionInfo;
			break;
		}

		if (!VersionID.f_IsValid())
		{
			if (_Flags & EFindVersionFlag_ForAdd)
			{
				if (_AllowedBranches.f_IsEmpty())
				{
					if (_RequiredTags.f_IsEmpty())
						o_Error = "No version found for application";
					else
						o_Error = "No version with the required tags found for application";
				}
				else
				{
					if (_RequiredTags.f_IsEmpty())
						o_Error = "No version found for application in the allowed branches";
					else
						o_Error = "No version with the required tags found for application in the allowed branches";
				}
			}
			else
			{
				if (_RequiredTags.f_IsEmpty())
					o_Error = "No version in the same branch as the currently installed version was found";
				else
					o_Error = "No version with the required tags and in the same branch as the currently installed version was found";
			}
			return {};
		}

		if (_Flags & EFindVersionFlag_ForAdd)
			return VersionID;

		// Update selection uses the installed version recorded when application state is saved after file replacement. A candidate with the same
		// version and timestamp is rejected as already installed once the update finishes. A failed reinstall of the finished build from a local
		// package keeps it counted as finished: the failure prevents launches, and the operator who ran it retries it.
		bool bCurrentFinished = _pApplication->m_LastInstalledVersionFinished == CurrentVersionID && _pApplication->m_LastInstalledVersionInfoFinished.m_Time == CurrentVersionInfo.m_Time;

		// A local package can get the timestamp of a copy that discarded its file times. Compare higher IDs on the same branch without using
		// that time. Use the timestamp for the same ID and for different branches.
		auto fIsHigherOnSameBranch = [&](CVersionManager::CVersionIDAndPlatform const &_VersionID)
			{
				return _VersionID.m_VersionID.m_Branch == CurrentVersionID.m_VersionID.m_Branch && _VersionID.m_VersionID > CurrentVersionID.m_VersionID;
			}
		;

		// Any version is newer than none, which an earlier AppManager could install from a package without version info. An installed version
		// has a valid time: startup gives one that an earlier AppManager installed without a time the earliest time.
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
			// Versions further back have older timestamps, so only a higher ID on the installed branch or a build of the installed ID that the
			// first pass accepts, a newer rebuild or the installed build that hasn't finished, can still qualify. When the newest build is a lower
			// ID on the installed branch, builds of other branches published before it stay unselected, as on master, until a newer build is
			// published. The scan sees only the cached versions, which a subscription fills with the newest ones, so a higher ID on the installed
			// branch that is older than all of them is found with the next build published. A build of the installed ID qualifies only on the
			// installed platform: an operator who switches platforms with --platform names the version when the newest build of the target
			// platform is a lower ID.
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

				if (!fMatchesBranchesAndTags(RemoteVersion.f_GetVersionID(), RemoteVersion.m_VersionInfo))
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

		// The builds of a branch are published in version order, so a failed version is the highest one available and a higher ID with an older
		// timestamp is not passed over. A failed version holds automatic updates until a newer build is published. Persisted state records only
		// the last failure stage, as on master, so an attempt that a restart interrupts after an earlier failure counts as failed at that stage.
		if
		(
			!(_Flags & EFindVersionFlag_RetryFailed)
			&& _pApplication->m_LastTriedInstalledVersion.f_IsValid()
			&& VersionID == _pApplication->m_LastTriedInstalledVersion
			&& o_VersionInfo.m_Time == _pApplication->m_LastTriedInstalledVersionInfo.m_Time
			&& o_VersionInfo.m_RetrySequence == _pApplication->m_LastTriedInstalledVersionInfo.m_RetrySequence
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

	void CAppManagerActor::fp_AutoUpdate_Update()
	{
		if (mp_bPendingSelfUpdateInProgress || mp_State.m_bStoppingApp)
			return;

		// Other version managers can still be sending newer versions. The end of each delay checks again, and the next dependency pass checks
		// when a delay ends without checking.
		if (mp_nAutoUpdateDelays)
		{
			mp_bPendingAutoUpdate = true;
			return;
		}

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

			if (pApplication->f_IsInProgress())
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "In progress, reschedule '{}': {}", pApplication->m_Name, pApplication->f_InProgressDescription());
				bReschedule = true;
				continue;
			}

			// A settings batch of the shared Colima VM starts the environments it stops once it stopped all of them, and an update would start
			// the environment of its application, also a stopped one in the Colima VM, before that. The batch ends with a dependency pass, which
			// runs the rescheduled check.
			if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
			{
				auto *pEnvironment = mp_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment);
				if (pEnvironment && fp_EnvironmentWaitsForSettingsRestart(*pEnvironment))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Waiting for the settings restart of its environment, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}
			}

			if (auto pEnvironment = fp_ApplicationRemoteStorageEnvironment(*pApplication))
			{
				// Staging refuses an environment stopped manually, and the download and staging refuse closed encrypted storage of its parent.
				// Both can last indefinitely, so they don't keep the check rescheduled, which would make each dependency pass retry the failed
				// downloads of other applications. The --environment-start or --environment-restart that ends a manual stop and the open of
				// the encryption or a close of it that fails schedule the check.
				CStr StorageError;
				CAppManagerInterface::EStatusSeverity StorageSeverity;
				if (pEnvironment->m_bStoppedManually || !fp_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Its environment is stopped or its storage is closed, skip '{}'", pApplication->m_Name);
					continue;
				}

				// An environment that refuses file applies would refuse the update before it stops the application, and staging refuses an
				// environment whose container a pull replaces or whose window session has no agent yet, which would hold the version. The
				// restart or stop that refuses them and the replacement end with a dependency pass, and the agent of a window session runs the
				// check when it connects, as does the end of a window session whose agent never connected.
				if (pEnvironment->f_RefusesFileApplies() || pEnvironment->m_bReplacingContainerAfterPull || (pEnvironment->m_bWindowOpen && !pEnvironment->m_AgentInterface))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Its environment refuses file applies, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}

				// Staging refuses the start it needs while the delay after a failed start or a lost agent holds automatic starts, but only after the
				// download and unpack, which each pass would then repeat. The delay ends with a dependency pass, which runs the rescheduled check.
				bool bStartsEnvironment = !pEnvironment->m_bStarting && (!pEnvironment->f_IsStarted() || pEnvironment->m_bStopping || pEnvironment->m_nStopsWaitingForStart);
				if (bStartsEnvironment && pEnvironment->m_nAutoStartDelays)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Its environment waits for the delay after a failed start, reschedule '{}'", pApplication->m_Name);
					bReschedule = true;
					continue;
				}
			}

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
