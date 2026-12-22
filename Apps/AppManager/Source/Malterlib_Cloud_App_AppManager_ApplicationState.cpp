// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		// Use the Unix epoch if the metadata has no valid timestamp and the version ID is valid, so update selection can compare the builds.
		CVersionManager::CVersionInformation fg_VersionInfoFromJson(CEJsonSortedYaml const &_Json, CVersionManager::CVersionIDAndPlatform const &_Version)
		{
			auto VersionInfo = CVersionManager::CVersionInformation::fs_FromJson(_Json);
			if (!VersionInfo.m_Time.f_IsValid() && _Version.f_IsValid())
				VersionInfo.m_Time = CTimeConvert::fs_FromUnixMilliseconds(0);
			return VersionInfo;
		}

		CEJsonSortedYaml fg_RegisterInfoToJson(CDistributedAppInterfaceServer::CRegisterInfo const &_RegisterInfo)
		{
			CEJsonSortedYaml RegisterInfo;
			RegisterInfo.f_Object();
			RegisterInfo["UpdateType"] = _RegisterInfo.m_UpdateType;

			if (_RegisterInfo.m_Resources_Files)
				RegisterInfo["ResourcesFiles"] = *_RegisterInfo.m_Resources_Files;

			if (_RegisterInfo.m_Resources_FilesPerProcess)
				RegisterInfo["ResourcesFilesPerProcess"] = *_RegisterInfo.m_Resources_FilesPerProcess;

			if (_RegisterInfo.m_Resources_Threads)
				RegisterInfo["ResourcesThreads"] = *_RegisterInfo.m_Resources_Threads;

			if (_RegisterInfo.m_Resources_Processes)
				RegisterInfo["ResourcesProcesses"] = *_RegisterInfo.m_Resources_Processes;

			if (_RegisterInfo.m_Resources_MaxMapCount)
				RegisterInfo["ResourcesMaxMapCount"] = *_RegisterInfo.m_Resources_MaxMapCount;

			return RegisterInfo;
		}
	}

	TCFuture<void> CAppManagerActor::fp_ReadState()
	{
		bool bChangedDatabase = false;
		auto CaptureScope = co_await g_CaptureExceptions;

		CPendingSelfupdate PendingSelfUpdate;

		mp_PauseReportingForSecondsAtShutdown = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("PauseReportingForSecondsAtShutdown", mp_PauseReportingForSecondsAtShutdown).f_Float();

		if (auto *pUserNameTransform = mp_State.m_ConfigDatabase.m_Data.f_GetMember("UserGroupNameTransform"))
			mp_pUniqueUserGroup->m_UserGroupNameTransform = pUserNameTransform->f_String();

		if (auto *pPendingSelfUpdateProcess = mp_State.m_StateDatabase.m_Data.f_GetMember("PendingSelfUpdateProcess"))
		{
			PendingSelfUpdate = fsp_PendingSelfUpdateFromRecord(*pPendingSelfUpdateProcess);

			// Consume the pending record at startup. If another restart interrupts reporting, the installed build can still be selected as
			// unfinished.
			mp_State.m_StateDatabase.m_Data.f_RemoveMember("PendingSelfUpdateProcess");
			bChangedDatabase = true;
		}

		if (auto pApplication = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications"))
		{
			for (auto &ApplicationEntry : pApplication->f_Object())
			{
				CStr const &Name = ApplicationEntry.f_Name();
				auto &ApplicationJson = ApplicationEntry.f_Value();

				auto &Application = *(mp_Applications[Name] = fg_Construct(Name, this));

				fsp_ReadApplicationSettings(ApplicationJson, Application.m_Settings);
				fsp_ReadApplicationVersions(ApplicationJson, Application, PendingSelfUpdate);
				fsp_ReadApplicationState(ApplicationJson, Application);

				if (fp_AddOwnHostToKnownRemoteApplications(Application.m_Settings))
					bChangedDatabase = true;
			}
		}

		if (fp_ReadKnownRemoteApplications())
			bChangedDatabase = true;

		mp_pEnvironmentManager->f_ReadEnvironmentsState();

		if (!PendingSelfUpdate.m_Name.f_IsEmpty())
			fp_StartPendingSelfUpdateReporting(PendingSelfUpdate);

		if (bChangedDatabase)
			co_await fp_SaveStateDatabase();

		co_return {};
	}

	void CAppManagerActor::fsp_ReadApplicationSettings(CEJsonSortedYaml &o_Json, CApplicationSettings &o_Settings)
	{
		o_Settings.m_Executable = o_Json["Executable"].f_String();
		o_Settings.m_RunAsUser = o_Json["RunAsUser"].f_String();
#ifdef DPlatformFamily_Windows
		if (auto pValue = o_Json.f_GetMember("RunAsUserPassword", EJsonType_String))
			o_Settings.m_RunAsUserPassword = pValue->f_String();
#endif
		o_Settings.m_RunAsGroup = o_Json["RunAsGroup"].f_String();

		if (auto pValue = o_Json.f_GetMember("RunAsUserHasShell", EJsonType_Boolean))
			o_Settings.m_bRunAsUserHasShell = pValue->f_Boolean();

		if (auto *pValue = o_Json.f_GetMember("OSDependencies", EJsonType_Object))
		{
			for (auto &Selector : pValue->f_Object())
			{
				auto &Packages = o_Settings.m_OSDependencies[Selector.f_Name()];
				for (auto &Package : Selector.f_Value().f_Array())
					Packages.f_Insert(Package.f_String());
			}
		}

		if (auto *pValue = o_Json.f_GetMember("Backup"))
			fsp_ReadBackupSettings(*pValue, o_Settings);

		if (auto pValue = o_Json.f_GetMember("DistributedApp", EJsonType_Boolean))
			o_Settings.m_bDistributedApp = pValue->f_Boolean();
		for (auto &Parameter : o_Json["Parameters"].f_Array())
			o_Settings.m_ExecutableParameters.f_Insert(Parameter.f_String());
		o_Settings.m_EncryptionStorage = o_Json["EncryptionStorage"].f_String();
		if (auto pValue = o_Json.f_GetMember("EncryptionFileSystem", EJsonType_String))
			o_Settings.m_EncryptionFileSystem = pValue->f_String();
		else if (!o_Settings.m_EncryptionStorage.f_IsEmpty())
			o_Settings.m_EncryptionFileSystem = "zfs";
		if (auto pValue = o_Json.f_GetMember("ParentApplication", EJsonType_String))
			o_Settings.m_ParentApplication = pValue->f_String();
		if (auto pValue = o_Json.f_GetMember("VersionManagerApplication", EJsonType_String))
			o_Settings.m_VersionManagerApplication = pValue->f_String();
		if (auto pValue = o_Json.f_GetMember("AutoUpdate", EJsonType_Boolean))
			o_Settings.m_bAutoUpdate = pValue->f_Boolean();

		{
			auto pValue = o_Json.f_GetMember("UpdateTags", EJsonType_Array);
			if (!pValue)
				pValue = o_Json.f_GetMember("AutoUpdateTags", EJsonType_Array);

			if (pValue)
			{
				for (auto &Tag : pValue->f_Array())
					o_Settings.m_UpdateTags[Tag.f_String()];
			}
		}

		{
			auto pValue = o_Json.f_GetMember("UpdateBranches", EJsonType_Array);
			if (!pValue)
				pValue = o_Json.f_GetMember("AutoUpdateBranches", EJsonType_Array);

			if (pValue)
			{
				for (auto &Tag : pValue->f_Array())
					o_Settings.m_UpdateBranches[Tag.f_String()];
			}
		}
		if (auto pValue = o_Json.f_GetMember("UpdateScripts", EJsonType_Object))
		{
			o_Settings.m_UpdateScripts.m_PreUpdate = (*pValue)["PreUpdate"].f_String();
			o_Settings.m_UpdateScripts.m_PostUpdate = (*pValue)["PostUpdate"].f_String();
			o_Settings.m_UpdateScripts.m_PostLaunch = (*pValue)["PostLaunch"].f_String();
			o_Settings.m_UpdateScripts.m_OnError = (*pValue)["OnError"].f_String();
		}
		if (auto pValue = o_Json.f_GetMember("SelfUpdateSource", EJsonType_Boolean))
			o_Settings.m_bSelfUpdateSource = pValue->f_Boolean();
		if (auto pValue = o_Json.f_GetMember("UpdateGroup", EJsonType_String))
			o_Settings.m_UpdateGroup = pValue->f_String();
		if (auto pValue = o_Json.f_GetMember("Dependencies", EJsonType_Array))
		{
			for (auto &Tag : pValue->f_Array())
				o_Settings.m_Dependencies[Tag.f_String()];
		}
		if (auto pValue = o_Json.f_GetMember("StopOnDependencyFailure", EJsonType_Boolean))
			o_Settings.m_bStopOnDependencyFailure = pValue->f_Boolean();
		if (auto pValue = o_Json.f_GetMember("AppManagerVersion", EJsonType_Integer))
			o_Settings.m_AppManagerVersion = pValue->f_Integer();
		else
			o_Settings.m_AppManagerVersion = 0;

		if (auto pValue = o_Json.f_GetMember("LaunchInProcess", EJsonType_Boolean))
			o_Settings.m_bLaunchInProcess = pValue->f_Boolean();

		if (auto pValue = o_Json.f_GetMember("LaunchEnvironment", EJsonType_String))
			o_Settings.m_LaunchEnvironment = pValue->f_String();
	}

	void CAppManagerActor::fsp_ReadBackupSettings(CEJsonSortedYaml &o_Json, CApplicationSettings &o_Settings)
	{
		if (o_Json["IncludeWildcards"].f_IsArray())
		{
			for (auto &Wildcard : o_Json["IncludeWildcards"].f_Array())
				o_Settings.m_Backup_IncludeWildcards[Wildcard.f_String()];
		}
		else
		{
			for (auto &Wildcard : o_Json["IncludeWildcards"].f_Object())
			{
				auto &Destination = o_Settings.m_Backup_IncludeWildcards[Wildcard.f_Name()];
				if (Wildcard.f_Value().f_IsNull())
					Destination = CDirectoryManifestConfig::CDestination{};
				else
					Destination = Wildcard.f_Value().f_String();
			}
		}
		for (auto &Wildcard : o_Json["ExcludeWildcards"].f_Array())
			o_Settings.m_Backup_ExcludeWildcards[Wildcard.f_String()];
		for (auto &Wildcard : o_Json["AddSyncFlagsWildcards"].f_Object())
			o_Settings.m_Backup_AddSyncFlagsWildcards[Wildcard.f_Name()] = CDirectoryManifestFile::fs_ParseSyncFlags(Wildcard.f_Value());
		for (auto &Wildcard : o_Json["RemoveSyncFlagsWildcards"].f_Object())
			o_Settings.m_Backup_RemoveSyncFlagsWildcards[Wildcard.f_Name()] = CDirectoryManifestFile::fs_ParseSyncFlags(Wildcard.f_Value());

		o_Settings.m_Backup_NewBackupInterval = CTimeSpanConvert::fs_CreateSpanFromHours(o_Json["NewBackupIntervalHours"].f_Float());
		o_Settings.m_bBackupEnabled = o_Json["Enabled"].f_Boolean();
	}

	CEJsonSortedYaml CAppManagerActor::fsp_BackupSettingsToJson(CApplicationSettings const &_Settings)
	{
		CEJsonSortedYaml BackupJson;
		BackupJson.f_Object();
		{
			auto &Json = BackupJson["IncludeWildcards"] = CEJsonSortedYaml();
			Json.f_Object();
			for (auto &Destination : _Settings.m_Backup_IncludeWildcards)
			{
				auto &DestinationJson = Json[_Settings.m_Backup_IncludeWildcards.fs_GetKey(Destination)];

				if (Destination)
					DestinationJson = *Destination;
				else
					DestinationJson = nullptr;
			}
		}
		{
			auto &Json = BackupJson["ExcludeWildcards"];
			Json.f_Array().f_Clear();
			for (auto &Wildcard : _Settings.m_Backup_ExcludeWildcards)
				Json.f_Insert(Wildcard);
		}
		{
			auto &Json = BackupJson["AddSyncFlagsWildcards"] = CEJsonSortedYaml();
			Json.f_Object();
			for (auto &Flags : _Settings.m_Backup_AddSyncFlagsWildcards)
				Json[_Settings.m_Backup_AddSyncFlagsWildcards.fs_GetKey(Flags)] = CEJsonSortedYaml::fs_FromCompatible(CDirectoryManifestFile::fs_GenerateSyncFlags(Flags));
		}
		{
			auto &Json = BackupJson["RemoveSyncFlagsWildcards"] = CEJsonSortedYaml();
			Json.f_Object();
			for (auto &Flags : _Settings.m_Backup_RemoveSyncFlagsWildcards)
				Json[_Settings.m_Backup_RemoveSyncFlagsWildcards.fs_GetKey(Flags)] = CEJsonSortedYaml::fs_FromCompatible(CDirectoryManifestFile::fs_GenerateSyncFlags(Flags));
		}
		BackupJson["NewBackupIntervalHours"] = CTimeSpanConvert(_Settings.m_Backup_NewBackupInterval).f_GetHoursFloat();
		BackupJson["Enabled"] = _Settings.m_bBackupEnabled;

		return BackupJson;
	}

	void CAppManagerActor::fsp_ReadApplicationVersions(CEJsonSortedYaml &o_Json, CApplication &o_Application, CPendingSelfupdate &o_PendingSelfUpdate)
	{
		if (auto pValue = o_Json.f_GetMember("LastInstalledVersion", EJsonType_Object))
			o_Application.m_LastInstalledVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		if (auto pValue = o_Json.f_GetMember("LastInstalledVersionInfo", EJsonType_Object))
			o_Application.m_LastInstalledVersionInfo = fg_VersionInfoFromJson(*pValue, o_Application.m_LastInstalledVersion);

		if (o_PendingSelfUpdate.m_Name == o_Application.m_Name && (!o_PendingSelfUpdate.m_VersionID.f_IsValid() || !o_PendingSelfUpdate.m_VersionTime.f_IsValid()))
		{
			o_PendingSelfUpdate.m_VersionID = o_Application.m_LastInstalledVersion;
			o_PendingSelfUpdate.m_VersionTime = o_Application.m_LastInstalledVersionInfo.m_Time;
			o_PendingSelfUpdate.m_VersionRetrySequence = o_Application.m_LastInstalledVersionInfo.m_RetrySequence;
			o_PendingSelfUpdate.m_bVersionFromInstalled = true;
		}

		if (auto pValue = o_Json.f_GetMember("LastInstalledVersionFinished", EJsonType_Object))
			o_Application.m_LastInstalledVersionFinished = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		else
			o_Application.m_LastInstalledVersionFinished = o_Application.m_LastInstalledVersion;

		if (auto pValue = o_Json.f_GetMember("LastInstalledVersionInfoFinished", EJsonType_Object))
			o_Application.m_LastInstalledVersionInfoFinished = fg_VersionInfoFromJson(*pValue, o_Application.m_LastInstalledVersionFinished);
		else
			o_Application.m_LastInstalledVersionInfoFinished = o_Application.m_LastInstalledVersionInfo;

		if (auto pValue = o_Json.f_GetMember("LastTriedInstalledVersion", EJsonType_Object))
			o_Application.m_LastTriedInstalledVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		if (auto pValue = o_Json.f_GetMember("LastTriedInstalledVersionInfo", EJsonType_Object))
			o_Application.m_LastTriedInstalledVersionInfo = fg_VersionInfoFromJson(*pValue, o_Application.m_LastTriedInstalledVersion);
		if (auto pValue = o_Json.f_GetMember("LastTriedInstalledVersionError", EJsonType_String))
			o_Application.m_LastTriedInstalledVersionError = pValue->f_String();

		if (auto pValue = o_Json.f_GetMember("NewestUnconditionalVersion", EJsonType_Object))
			o_Application.m_NewestUnconditionalVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		if (auto pValue = o_Json.f_GetMember("NewestUnconditionalVersionInfo", EJsonType_Object))
			o_Application.m_NewestUnconditionalVersionInfo = CVersionManager::CVersionInformation::fs_FromJson(*pValue);

		if (auto pValue = o_Json.f_GetMember("WantVersion", EJsonType_Object))
			o_Application.m_WantVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		if (auto pValue = o_Json.f_GetMember("WantVersionInfo", EJsonType_Object))
			o_Application.m_WantVersionInfo = CVersionManager::CVersionInformation::fs_FromJson(*pValue);

		if (auto pValue = o_Json.f_GetMember("LastFailedInstalledVersionFailureStage", EJsonType_Integer))
			o_Application.m_LastFailedInstalledVersionFailureStage = (EUpdateStage)pValue->f_Integer();
		else
			o_Application.m_LastFailedInstalledVersionFailureStage = EUpdateStage::EUpdateStage_Failed;

		fsp_ReadMigratedVersion(o_Json, o_Application, o_PendingSelfUpdate);

		if
		(
			o_Application.m_LastTriedInstalledVersion != o_Application.m_LastInstalledVersionFinished
			|| o_Application.m_LastTriedInstalledVersionInfo.m_Time != o_Application.m_LastInstalledVersionInfoFinished.m_Time
			|| o_Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != o_Application.m_LastInstalledVersionInfoFinished.m_RetrySequence
		)
		{
			if
			(
				(
					o_Application.m_Name != o_PendingSelfUpdate.m_Name
					|| o_Application.m_LastTriedInstalledVersion != o_PendingSelfUpdate.m_VersionID
					|| o_Application.m_LastTriedInstalledVersionInfo.m_Time != o_PendingSelfUpdate.m_VersionTime
					|| o_Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != o_PendingSelfUpdate.m_VersionRetrySequence
				)
				&& (o_Application.m_LastFailedInstalledVersionFailureStage > EUpdateStage::EUpdateStage_DownloadVersion)
			)
			{
				o_Application.m_LastFailedInstalledVersion = o_Application.m_LastTriedInstalledVersion;
				o_Application.m_LastFailedInstalledVersionTime = o_Application.m_LastTriedInstalledVersionInfo.m_Time;
				o_Application.m_LastFailedInstalledVersionRetrySequence = o_Application.m_LastTriedInstalledVersionInfo.m_RetrySequence;
			}
		}
	}

	void CAppManagerActor::fsp_ReadMigratedVersion(CEJsonSortedYaml &o_Json, CApplication &o_Application, CPendingSelfupdate const &_PendingSelfUpdate)
	{
		// Infer migration state for legacy records. They can describe installed files whose migration failed.
		bool bFailureOfInstalledVersion
			= o_Application.m_LastTriedInstalledVersion == o_Application.m_LastInstalledVersion
			&& o_Application.m_LastTriedInstalledVersionInfo.m_Time == o_Application.m_LastInstalledVersionInfo.m_Time
			&& o_Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == o_Application.m_LastInstalledVersionInfo.m_RetrySequence
		;
		bool bPendingSelfUpdateOfInstalledVersion
			= _PendingSelfUpdate.m_Name == o_Application.m_Name
			&& _PendingSelfUpdate.m_VersionID == o_Application.m_LastInstalledVersion
			&& _PendingSelfUpdate.m_VersionTime == o_Application.m_LastInstalledVersionInfo.m_Time
		;
		bool bInstalledVersionMigrated
			= !bFailureOfInstalledVersion
			|| bPendingSelfUpdateOfInstalledVersion
			|| o_Application.m_LastFailedInstalledVersionFailureStage < EUpdateStage::EUpdateStage_SaveApplicationState
			||
			(
				o_Application.m_LastFailedInstalledVersionFailureStage >= EUpdateStage::EUpdateStage_StartNewApp
				&& o_Application.m_LastFailedInstalledVersionFailureStage <= EUpdateStage::EUpdateStage_Finished
			)
		;

		// An older AppManager can update the installed files after a rollback without updating the saved migration version. A subsequent
		// script can therefore receive an earlier migration version.
		if (auto pValue = o_Json.f_GetMember("LastMigratedVersion", EJsonType_Object))
			o_Application.m_LastMigratedVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
		else
			o_Application.m_LastMigratedVersion = bInstalledVersionMigrated ? o_Application.m_LastInstalledVersion : o_Application.m_LastInstalledVersionFinished;

		if (auto pValue = o_Json.f_GetMember("LastMigratedVersionInfo", EJsonType_Object))
			o_Application.m_LastMigratedVersionInfo = fg_VersionInfoFromJson(*pValue, o_Application.m_LastMigratedVersion);
		else
			o_Application.m_LastMigratedVersionInfo = bInstalledVersionMigrated ? o_Application.m_LastInstalledVersionInfo : o_Application.m_LastInstalledVersionInfoFinished;
	}

	void CAppManagerActor::fsp_ReadApplicationState(CEJsonSortedYaml &o_Json, CApplication &o_Application)
	{
		for (auto &File : o_Json["Files"].f_Array())
			o_Application.m_Files.f_Insert(File.f_String());

		if (auto pValue = o_Json.f_GetMember("LowPortExecutablesToGrant", EJsonType_Object))
		{
			for (auto &Member : pValue->f_Object())
			{
				if (Member.f_Value().f_IsString())
					o_Application.m_LowPortExecutablesToGrant[Member.f_Name()] = Member.f_Value().f_String();
			}
		}

		if (auto pValue = o_Json.f_GetMember("AssociatedHostID", EJsonType_String))
			o_Application.m_AssociatedHostID = pValue->f_String();

		if (auto pValue = o_Json.f_GetMember("PreventLaunchUser", EJsonType_Boolean))
			o_Application.m_bPreventLaunch_User = pValue->f_Boolean();
		if (auto pValue = o_Json.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean))
			o_Application.m_bPreventLaunch_Update = pValue->f_Boolean();
		if (auto pValue = o_Json.f_GetMember("SelfUpdatePending", EJsonType_Boolean))
			o_Application.m_bJustUpdated = pValue->f_Boolean();

		if (auto pRegisterInfo = o_Json.f_GetMember("RegisterInfo", EJsonType_Object))
		{
			if (auto pValue = pRegisterInfo->f_GetMember("UpdateType", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_UpdateType = (EDistributedAppUpdateType)pValue->f_Integer();
			if (auto pValue = pRegisterInfo->f_GetMember("ResourcesFiles", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_Resources_Files = pValue->f_Integer();
			if (auto pValue = pRegisterInfo->f_GetMember("ResourcesFilesPerProcess", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_Resources_FilesPerProcess = pValue->f_Integer();
			if (auto pValue = pRegisterInfo->f_GetMember("ResourcesThreads", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_Resources_Threads = pValue->f_Integer();
			if (auto pValue = pRegisterInfo->f_GetMember("ResourcesProcesses", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_Resources_Processes = pValue->f_Integer();
			if (auto pValue = pRegisterInfo->f_GetMember("ResourcesMaxMapCount", EJsonType_Integer))
				o_Application.m_RegisterInfo.m_Resources_MaxMapCount = pValue->f_Integer();
		}
	}

	bool CAppManagerActor::fp_AddOwnHostToKnownRemoteApplications(CApplicationSettings const &_Settings)
	{
		CRemoteApplicationKey RemoteKey{_Settings};
		if (!RemoteKey.f_TracksKnownHosts())
			return false;

		mp_KnownRemoteApplications[RemoteKey][mp_State.m_HostID];

		// Persist the local host under the application's update key so it remains known after the local application leaves that group.
		auto &KnownHostsState = mp_State.m_StateDatabase.m_Data["KnownRemoteApplications"][RemoteKey.m_Group][RemoteKey.m_VersionManagerApplication];
		if (KnownHostsState.f_GetMember(mp_State.m_HostID))
			return false;

		KnownHostsState[mp_State.m_HostID] = true;

		return true;
	}

	bool CAppManagerActor::fp_ReadKnownRemoteApplications()
	{
		auto *pKnownRemoteHosts = mp_State.m_StateDatabase.m_Data.f_GetMember("KnownRemoteApplications", EJsonType_Object);
		if (!pKnownRemoteHosts)
			return false;

		bool bChangedDatabase = false;
		TCVector<CStr> EmptyGroups;
		for (auto &Group : pKnownRemoteHosts->f_Object())
		{
			CRemoteApplicationKey RemoteKey;
			RemoteKey.m_Group = Group.f_Name();

			// Drop old entries with no VersionManager application so unrelated local packages cannot share a known-host list.
			if (Group.f_Value().f_RemoveMember(""))
			{
				bChangedDatabase = true;
				if (Group.f_Value().f_Object().f_IsEmpty())
				{
					EmptyGroups.f_Insert(Group.f_Name());
					continue;
				}
			}

			for (auto &Application : Group.f_Value().f_Object())
			{
				RemoteKey.m_VersionManagerApplication = Application.f_Name();

				for (auto &KnownHost : Application.f_Value().f_Object())
					mp_KnownRemoteApplications[RemoteKey][KnownHost.f_Name()];
			}
		}

		for (auto &Group : EmptyGroups)
			pKnownRemoteHosts->f_RemoveMember(Group);

		return bChangedDatabase;
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplicationJson(TCSharedPointer<CApplication> _pApplication)
	{
		auto &Application = *_pApplication;
		if (Application.m_bDeleted)
			co_return DMibErrorInstance("Application has been deleted");

		if (Application.m_bEphemeral)
			co_return {};

		auto &Settings = Application.m_Settings;

		auto &ApplicationJson = mp_State.m_StateDatabase.m_Data["Applications"][Application.m_Name];
		ApplicationJson["Executable"] = Settings.m_Executable;
		ApplicationJson["RunAsUser"] = Settings.m_RunAsUser;
		ApplicationJson["RunAsGroup"] = Settings.m_RunAsGroup;
		ApplicationJson["RunAsUserHasShell"] = Settings.m_bRunAsUserHasShell;
		ApplicationJson["DistributedApp"] = Settings.m_bDistributedApp;
		{
			auto &Parameters = ApplicationJson["Parameters"].f_Array();
			Parameters.f_Clear();
			for (auto &Parameter : Settings.m_ExecutableParameters)
				Parameters.f_Insert(Parameter);
		}
		ApplicationJson["EncryptionStorage"] = Settings.m_EncryptionStorage;
		ApplicationJson["EncryptionFileSystem"] = Settings.m_EncryptionFileSystem;
		ApplicationJson["ParentApplication"] = Settings.m_ParentApplication;
		ApplicationJson["VersionManagerApplication"] = Settings.m_VersionManagerApplication;
		ApplicationJson["LastInstalledVersion"] = Application.m_LastInstalledVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionInfo"] = Application.m_LastInstalledVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionFinished"] = Application.m_LastInstalledVersionFinished.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionInfoFinished"] = Application.m_LastInstalledVersionInfoFinished.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastMigratedVersion"] = Application.m_LastMigratedVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastMigratedVersionInfo"] = Application.m_LastMigratedVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersion"] = Application.m_LastTriedInstalledVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersionInfo"] = Application.m_LastTriedInstalledVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersionError"] = Application.m_LastTriedInstalledVersionError;
		{
			auto &ToGrant = ApplicationJson["LowPortExecutablesToGrant"] = CEJsonSortedYaml();
			ToGrant.f_Object();
			for (auto &Digest : Application.m_LowPortExecutablesToGrant)
				ToGrant[Application.m_LowPortExecutablesToGrant.fs_GetKey(Digest)] = Digest;
		}

		ApplicationJson["WantVersion"] = Application.m_WantVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["WantVersionInfo"] = Application.m_WantVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["NewestUnconditionalVersion"] = Application.m_NewestUnconditionalVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["NewestUnconditionalVersionInfo"] = Application.m_NewestUnconditionalVersionInfo.f_ToJson<CEJsonSortedYaml>();

		ApplicationJson["LastFailedInstalledVersionFailureStage"] = (uint32)Application.m_LastFailedInstalledVersionFailureStage;
		ApplicationJson["AutoUpdate"] = Settings.m_bAutoUpdate;

		{
			ApplicationJson.f_RemoveMember("AutoUpdateTags");
			auto &Array = ApplicationJson["UpdateTags"].f_Array();
			Array.f_Clear();
			for (auto &Tag : Settings.m_UpdateTags)
				Array.f_Insert(Tag);
		}
		{
			ApplicationJson.f_RemoveMember("AutoUpdateBranches");
			auto &Array = ApplicationJson["UpdateBranches"].f_Array();
			Array.f_Clear();
			for (auto &Branch : Settings.m_UpdateBranches)
				Array.f_Insert(Branch);
		}
		{
			auto &UpdateScripts = ApplicationJson["UpdateScripts"] = CEJsonSortedYaml();
			UpdateScripts.f_Object();
			UpdateScripts["PreUpdate"] = Settings.m_UpdateScripts.m_PreUpdate;
			UpdateScripts["PostUpdate"] = Settings.m_UpdateScripts.m_PostUpdate;
			UpdateScripts["PostLaunch"] = Settings.m_UpdateScripts.m_PostLaunch;
			UpdateScripts["OnError"] = Settings.m_UpdateScripts.m_OnError;
		}

		ApplicationJson["SelfUpdateSource"] = Settings.m_bSelfUpdateSource;
		ApplicationJson["Files"] = Application.m_Files;

		ApplicationJson["AssociatedHostID"] = Application.m_AssociatedHostID;
		ApplicationJson["UpdateGroup"] = Settings.m_UpdateGroup;
#ifdef DPlatformFamily_Windows
		ApplicationJson["RunAsUserPassword"] = Settings.m_RunAsUserPassword;
#endif

		{
			auto &Json = ApplicationJson["OSDependencies"] = CEJsonSortedYaml();
			Json.f_Object();
			for (auto &Packages : Settings.m_OSDependencies)
			{
				auto &PackagesJson = Json[Settings.m_OSDependencies.fs_GetKey(Packages)];
				PackagesJson.f_Array().f_Clear();
				for (auto &Package : Packages)
					PackagesJson.f_Insert(Package);
			}
		}

		ApplicationJson["Backup"] = fsp_BackupSettingsToJson(Settings);

		ApplicationJson["RegisterInfo"] = fg_RegisterInfoToJson(Application.m_RegisterInfo);

		{
			auto &Array = ApplicationJson["Dependencies"].f_Array();
			Array.f_Clear();
			for (auto &Dependency : Settings.m_Dependencies)
				Array.f_Insert(Dependency);
		}
		ApplicationJson["StopOnDependencyFailure"] = Settings.m_bStopOnDependencyFailure;

		ApplicationJson["PreventLaunchUser"] = Application.m_bPreventLaunch_User;
		ApplicationJson["PreventLaunchUpdate"] = Application.m_bPreventLaunch_Update;
		ApplicationJson["SelfUpdatePending"] = Settings.m_bSelfUpdateSource && Application.m_bJustUpdated;
		ApplicationJson["AppManagerVersion"] = Settings.m_AppManagerVersion;
		ApplicationJson["LaunchInProcess"] = Settings.m_bLaunchInProcess;
		ApplicationJson["LaunchEnvironment"] = Settings.m_LaunchEnvironment;

		co_return co_await mp_State.m_StateDatabase.f_Save();
	}
}
