// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Add(NStr::CStr _Name, CApplicationAdd _Add, CApplicationSettings _Settings)
	{
		CAppManagerActor::CApplicationSettings ApplicationSettings;
		EApplicationSetting ChangedSettings = EApplicationSetting_None;
		ApplicationSettings.f_FromInterfaceAdd(_Add, ChangedSettings);
		ApplicationSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		if (!_Settings.m_ExecutableParameters)
			ApplicationSettings.m_ExecutableParameters = {"--daemon-run-standalone"};

		CAddApplicationParams Params;
		Params.m_Name = fg_Move(_Name);
		Params.m_Settings = fg_Move(ApplicationSettings);
		Params.m_ChangedSettings = ChangedSettings;
		Params.m_Version = _Add.m_Version;
		Params.m_CallingHostInfo = fg_GetCallingHostInfo();
		Params.m_bForceOverwriteEncryption = _Add.m_bForceOverwriteEncryption;
		Params.m_bForceInstall = _Add.m_bForceInstall;
		Params.m_bSettingsFromVersionInfo = _Add.m_bSettingsFromVersionInfo;
		Params.m_fOnInfo = [](CStr const &_Info)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Add: {}", _Info);
			}
		;

		co_return co_await m_pThis->fp_AddApplication(fg_Move(Params));
	}

	auto CAppManagerActor::fp_AddApplication(CAddApplicationParams _Params) -> TCFuture<void>
	{
		TCSharedPointer<CAddApplicationState> pState = fg_Construct();
		auto &State = *pState;
		State.m_Params = fg_Move(_Params);
		State.m_bNullApplication = State.m_Params.m_FromLocalFile.f_IsEmpty() && State.m_Params.m_Settings.m_VersionManagerApplication.f_IsEmpty();
		State.m_Auditor = f_Auditor({}, State.m_Params.m_CallingHostInfo);
		auto &Auditor = State.m_Auditor;

		co_await fp_AddApplication_CheckPermissions(pState);

		if (!State.m_Params.m_bSettingsFromVersionInfo || State.m_bNullApplication)
		{
			CStr Error;
			if (!State.m_Params.m_Settings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		TCSharedPointer<CApplication> pApplication = fg_Construct(State.m_Params.m_Name, this);
		pApplication->m_Settings = State.m_Params.m_Settings;
		State.m_pApplication = pApplication;

		bool bDownload = State.m_Params.m_FromLocalFile.f_IsEmpty() && !State.m_bNullApplication;
		if (bDownload)
			co_await fp_AddApplication_SelectVersion(pState);

		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		State.m_pRemoteStorageEnvironment = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplication);

		if (CStr Error = mp_pEnvironmentManager->f_CheckApplicationEncryptionStorage(*pApplication); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (pApplication->f_IsChildApp())
		{
			auto *pParentApplication = mp_Applications.f_FindEqual(pApplication->m_Settings.m_ParentApplication);
			if (!pParentApplication)
				co_return Auditor.f_Exception(fg_Format("Parent application '{}' not found", pApplication->m_Settings.m_ParentApplication));

			if ((*pParentApplication)->f_IsChildApp())
				co_return Auditor.f_Exception("Parent application is not a root application");
			pApplication->m_pParentApplication = &**pParentApplication;
			pApplication->m_pParentApplication->m_Children.f_Insert(*pApplication);
		}

		auto Cleanup = g_OnScopeExitActor / [pApplication]
			{
				pApplication->f_Delete();
			}
		;

		if (fp_ApplicationExistsInState(pApplication->m_Name))
			co_return Auditor.f_Exception(fg_Format("Application with name '{}' already exists", pApplication->m_Name));

		// Reserve the application name before any add can write to its shared staging or install directories. The file systems of macOS and Windows usually
		// ignore case, and where the other application ends up can still change with the settings of its version.
		for (auto &pOther : mp_AddingApplications)
		{
			if (fg_AppManager_FoldFileName(pOther->m_Name) == fg_AppManager_FoldFileName(pApplication->m_Name))
				co_return Auditor.f_Exception(fg_Format("Application with name '{}' is already being added", pOther->m_Name));
		}

		// The settings of a local package, which can move the application to an environment, aren't known yet
		if (State.m_Params.m_FromLocalFile.f_IsEmpty())
		{
			if (CStr Sharing = fp_FindApplicationSharingDirectory(*pApplication); !Sharing.f_IsEmpty())
				co_return Auditor.f_Exception(fg_Format("Application '{}' would share the directory of application '{}'", pApplication->m_Name, Sharing));
		}

		mp_AddingApplications[pApplication->m_Name] = pApplication;
		auto fReleaseName = [this, Name = pApplication->m_Name, pApplication]
			{
				mp_AddingApplications.f_Remove(Name);
				mp_AddingApplicationsInStorage.f_Remove(Name);

				// Environments that mount the directory, and updates in them, wait while encrypted storage is set up there
				if (!pApplication->m_Settings.m_EncryptionStorage.f_IsEmpty())
				{
					mp_bPendingAutoUpdate = true;
					if (!mp_Shutdown.f_IsShuttingDown())
						fp_UpdateApplicationDependencies();
				}
			}
		;
		auto AddingScope = g_OnScopeExit / [&]
			{
				fReleaseName();
			}
		;

		// Read local package metadata before opening encrypted storage. Downloads may need that storage for staging before their metadata is available.
		if (!State.m_Params.m_FromLocalFile.f_IsEmpty())
			co_await fp_AddApplication_ReadLocalPackage(pState);
		else
			co_await fp_AddApplication_SetUpEncryptionBeforeDownload(pState);

		auto CleanupDownload = g_BlockingActorSubscription / [pDownloadDirectory = State.m_pDownloadDirectory, pSucceeded = State.m_pDownloadSucceeded]
			{
				fsp_CleanUpStagingDirectory(*pDownloadDirectory, *pSucceeded);
			}
		;

		if (bDownload)
			co_await fp_AddApplication_Download(pState);

		auto PendingInstall = co_await fp_AddApplication_ReserveInstall(pState);

#ifdef DPlatformFamily_Windows
		if (!pApplication->m_Settings.m_RunAsUser.f_IsEmpty() && pApplication->m_Settings.m_RunAsUserPassword.f_IsEmpty())
			pApplication->m_Settings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";

		// Forget any password generated for an earlier update before creating the account with the add's password. The cache entry stays
		// cleared if the add fails.
		if (!pApplication->m_Settings.m_RunAsUser.f_IsEmpty())
			mp_GeneratedRunAsPasswords.f_Remove(pApplication->m_Settings.m_RunAsUser);
#endif
		State.m_Params.m_fOnInfo("Unpacking application");

		// An executable in environment-managed storage needs a package to create its guest application directory.
		TCVector<CStr> Files;
		if (!State.m_pRemoteStorageEnvironment)
			Files = co_await fp_AddApplication_InstallOnHost(pState);
		else if (!State.m_bNullApplication)
			Files = co_await fp_AddApplication_InstallInEnvironment(pState);

		if (fp_ApplicationExistsInState(pApplication->m_Name))
			co_return Auditor.f_Exception(fg_Format("Application with name '{}' already exists", pApplication->m_Name));

		// An installed application can have the same name in a different case, which guest storage can treat as the same.
		if (CStr Sharing = mp_pEnvironmentManager->f_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

		if (CleanupDownload)
		{
			*State.m_pDownloadSucceeded = true;
			co_await CleanupDownload->f_Destroy();
		}

		pApplication->m_Files = fg_Move(Files);

		mp_Applications[pApplication->m_Name] = pApplication;
		Cleanup->f_Clear();

		auto InProgressScope = pApplication->f_SetInProgress("Add Application");

		PendingInstall.f_Release();

		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		pApplication->m_LastInstalledVersionFinished = pApplication->m_LastInstalledVersion;
		pApplication->m_LastInstalledVersionInfoFinished = pApplication->m_LastInstalledVersionInfo;
		pApplication->m_LastMigratedVersion = pApplication->m_LastInstalledVersion;
		pApplication->m_LastMigratedVersionInfo = pApplication->m_LastInstalledVersionInfo;

		fp_OnApplicationAdded(pApplication);

		fp_SubscribeAddedAgentDistribution(*pApplication);

		// For a self-update source, save the pending update before launch so the next start can still apply it if shutdown refuses launch.
		pApplication->m_bJustUpdated = true;
		co_await (fp_UpdateApplicationJson(pApplication) % "Failed to save state" % Auditor);

		// Once the application is saved, the saved state reserves its name. Release the add reservation before the launch waits so a forced
		// removal and a new add can reuse the name.
		AddingScope.f_Clear();
		fReleaseName();

		auto LaunchResult = co_await fp_LaunchApp(pApplication, false).f_Wrap();

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("The application was removed while it was being added");
		else if (pApplication->m_bForceRemoving)
			co_return Auditor.f_Exception("The application is being removed");
		else if (!LaunchResult)
			co_return Auditor.f_Exception("Failed to launch app. Will retry periodically: {}"_f << LaunchResult.f_GetExceptionStr());

		CAppLaunchResult AppLaunchResult = fg_Move(*LaunchResult);

		State.m_Params.m_fOnInfo("Application was successfully added");
		Auditor.f_Info("Application added");
		if (AppLaunchResult.m_StartupError)
			State.m_Params.m_fOnInfo("Application startup failed: {}"_f << AppLaunchResult.m_StartupError);

		co_await fg_Move(DestroyInProgress);
		co_await fp_SyncNotifications(State.m_Params.m_Name);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_AddApplication_CheckPermissions(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationAdd"}};
		Permissions["App"] =
			{
				CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", State.m_Params.m_Name)}.f_Description("Access application {} in AppManager"_f << State.m_Params.m_Name)
			}
		;
		if (!State.m_Params.m_Settings.m_VersionManagerApplication.f_IsEmpty())
			Permissions["Version"] = {{"AppManager/VersionAppAll", fg_Format("AppManager/VersionApp/{}", State.m_Params.m_Settings.m_VersionManagerApplication)}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Add application to AppManager", Permissions, State.m_Params.m_CallingHostInfo) % "Permission denied adding application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application add, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application add, app name)", Permissions["App"]);

		if (auto *pVersion = HasPermissions.f_FindEqual("Version"))
		{
			if (!*pVersion)
				co_return Auditor.f_AccessDenied("(Application add, version application)", Permissions["Version"]);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_AddApplication_SelectVersion(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;
		CStr VersionManagerApplication = State.m_Params.m_Settings.m_VersionManagerApplication;

		CStr Platform = DMalterlibCloudPlatform;
		if (auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(State.m_Params.m_Settings.m_LaunchEnvironment))
			Platform = (*pEnvironment)->m_Settings.f_Traits().m_GuestPlatform;
		if (State.m_Params.m_Version && !State.m_Params.m_Version->m_Platform.f_IsEmpty())
			Platform = State.m_Params.m_Version->m_Platform;
		if (!CVersionManager::fs_IsValidPlatform(Platform))
			co_return Auditor.f_Exception("Invalid platform format");

		bool bExplicitVersion = State.m_Params.m_Version && State.m_Params.m_Version->m_VersionID.f_IsValid();

		// Subscribe before looking up the application. VersionManager may offer the application only for this platform.
		if (!bExplicitVersion)
			co_await fp_VersionManagerSubscribePlatforms({Platform});

		auto *pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(VersionManagerApplication);

		if (pVersionManagerApplication || State.m_Params.m_Version)
		{
			if (bExplicitVersion)
			{
				State.m_VersionID.m_Platform = Platform;
				State.m_VersionID.m_VersionID = State.m_Params.m_Version->m_VersionID;
			}
			else
			{
				CStr Error;
				CVersionManager::CVersionInformation VersionInfo;
				bool bNewestUnconditionalVersionChanged = false;
				State.m_VersionID = CAppManagerActor::fp_FindVersion
					(
						pApplication
						, pApplication->m_Settings.m_UpdateTags
						, pApplication->m_Settings.m_UpdateBranches
						, Platform
						, Error
						, EFindVersionFlag_ForAdd
						, VersionInfo
						, pApplication->m_NewestUnconditionalVersion
						, pApplication->m_NewestUnconditionalVersionInfo
						, bNewestUnconditionalVersionChanged
					)
				;

				if (!State.m_VersionID.f_IsValid())
					co_return Auditor.f_Exception(fg_Format("No suitable version found for application '{}': {}", VersionManagerApplication, Error));
			}
		}
		else
		{
			co_return Auditor.f_Exception
				(
					fg_Format
					(
						"No such application '{}' found for connected version managers with known platforms '{vs,vb}'.\n"
						"You might have to specify version and platform manually if a non-default platform is used."
						, VersionManagerApplication
						, mp_KnownPlatforms
					)
				)
			;
		}

		co_return {};
	}

	void CAppManagerActor::fp_AddApplication_ApplyVersion
		(
			CAddApplicationState &_State
			, CVersionManager::CVersionIDAndPlatform const &_VersionID
			, CVersionManager::CVersionInformation const &_VersionInfo
		)
	{
		auto &pApplication = _State.m_pApplication;

		if (_State.m_Params.m_bSettingsFromVersionInfo)
		{
			CApplicationSettings NewSettings = pApplication->m_Settings;
			CApplicationSettings VersionInfoSettings;
			EApplicationSetting NewChangedSettings = EApplicationSetting_None;
			try
			{
				VersionInfoSettings.f_FromVersionInfo(_VersionInfo, NewChangedSettings);
			}
			catch (CException const &_Exception)
			{
				DMibError(fg_Format("Failed to get settings from version info: {}", _Exception));
			}
			NewSettings.f_ApplySettings(NewChangedSettings, VersionInfoSettings);

			NewSettings.f_ApplySettings(_State.m_Params.m_ChangedSettings, pApplication->m_Settings);

			CStr Error;
			if (!NewSettings.f_Validate(Error))
				DMibError(Error);

			pApplication->m_Settings = NewSettings;
		}

		pApplication->m_LastInstalledVersion = _VersionID;
		pApplication->m_LastInstalledVersionInfo = _VersionInfo;
		pApplication->m_LastTriedInstalledVersion = _VersionID;
		pApplication->m_LastTriedInstalledVersionInfo = _VersionInfo;

		fp_VersionManagerSubscribePlatforms({_VersionID.m_Platform}) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to subscribe to versions for a new platform");
	}

	TCFuture<void> CAppManagerActor::fp_AddApplication_ReadLocalPackage(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		auto PackageInfo = co_await
			(
				fp_ReadPackageVersionInfo(State.m_Params.m_FromLocalFile, State.m_Params.m_Settings.m_UpdateTags) % "Failed to read version info from package" % Auditor
			)
		;

		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to apply version info from package" % Auditor);
			fp_AddApplication_ApplyVersion(State, PackageInfo.m_VersionID, PackageInfo.m_VersionInfo);
		}

		// An agent distribution adopts the version source in its package metadata even when the add ignores package settings. Other local
		// adds adopt it only when they use package settings.
		bool bTakeUpdateSource = State.m_Params.m_bSettingsFromVersionInfo || !pApplication->f_AgentDistributionPlatform().f_IsEmpty();

		// Require access to the version manager application even when the package supplies its name.
		if (bTakeUpdateSource && PackageInfo.m_Application != State.m_Params.m_Settings.m_VersionManagerApplication)
		{
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> VersionPermissions;
			VersionPermissions["Version"] = {{"AppManager/VersionAppAll", fg_Format("AppManager/VersionApp/{}", PackageInfo.m_Application)}};

			NContainer::TCMap<NStr::CStr, bool> HasVersionPermissions = co_await
				(
					mp_Permissions.f_HasPermissions("Add application to AppManager", VersionPermissions, State.m_Params.m_CallingHostInfo) % "Permission denied adding application" % Auditor
				)
			;

			if (!HasVersionPermissions["Version"])
				co_return Auditor.f_AccessDenied("(Application add, version application of the package)", VersionPermissions["Version"]);
		}

		if (bTakeUpdateSource)
			pApplication->m_Settings.m_VersionManagerApplication = PackageInfo.m_Application;

		State.m_SourcePath = State.m_Params.m_FromLocalFile;

		co_return {};
	}

	// Set up encrypted storage before downloading into it. For a local package, check its final settings before preparing the storage used
	// for installation.
	TCFuture<void> CAppManagerActor::fp_AddApplication_SetUpEncryptionBeforeDownload(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		// Check environment access before downloading into its staged storage. The download pins the environment while it writes.
		if (State.m_pRemoteStorageEnvironment)
			co_await mp_pEnvironmentManager->f_CheckEnvironmentAccess(State.m_pRemoteStorageEnvironment->m_Name, State.m_Params.m_CallingHostInfo);

		// Refuse an add that would download, start an environment or mount encrypted storage after shutdown begins. The stop pass may
		// already have collected the applications it closes.
		if (mp_State.m_bStoppingApp && (!State.m_bNullApplication || !pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty() || !pApplication->m_Settings.m_EncryptionStorage.f_IsEmpty()))
			co_return Auditor.f_Exception("The AppManager is shutting down");

		if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentApplicationAccount(pApplication->m_Name, pApplication->m_Settings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		co_await (mp_pEnvironmentManager->f_ReleaseNewEncryptedStorage(pApplication) % Auditor);
		co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Setup, State.m_Params.m_bForceOverwriteEncryption) % Auditor);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_AddApplication_Download(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;
		CStr VersionManagerApplication = State.m_Params.m_Settings.m_VersionManagerApplication;

		// Reserve the application name in the environment before starting the download. Case-insensitive storage can map another spelling
		// to the same directory.
		if (CStr Sharing = mp_pEnvironmentManager->f_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

		if (State.m_pRemoteStorageEnvironment)
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			mp_AddingApplicationsInStorage[pApplication->m_Name] = pApplication;
		}

		CStr DownloadDirectoryRoot;
		if (State.m_pRemoteStorageEnvironment)
			DownloadDirectoryRoot = mp_pEnvironmentManager->f_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / pApplication->m_Name / "Download";
		else
			DownloadDirectoryRoot = pApplication->f_GetDirectory() / "TempVersionDownload";
		CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();

		// Record the download path before starting the transfer so failure or rejection can still trigger cleanup.
		*State.m_pDownloadDirectory = DownloadDirectory;

		// Hold the staging lease until download writes end. Closing encryption must wait because the receiver accesses storage by path.
		CEnvironmentLease DownloadStaging;

		if (State.m_pRemoteStorageEnvironment)
		{
			// Keep the environment registered while the download holds its staging lease so encryption close can find the
			// write.
			auto *pCurrentEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(State.m_pRemoteStorageEnvironment->m_Name);
			if (!pCurrentEnvironment || *pCurrentEnvironment != State.m_pRemoteStorageEnvironment)
				co_return Auditor.f_Exception(fg_Format("Launch environment '{}' is being removed", State.m_pRemoteStorageEnvironment->m_Name));

			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(State.m_pRemoteStorageEnvironment->m_Name); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			DownloadStaging = State.m_pRemoteStorageEnvironment->f_HoldForHostStaging();
		}

		State.m_Params.m_fOnInfo(fg_Format("Downloading version '{}' from version managers", State.m_VersionID));
		auto VersionInfo = co_await
			(
				fp_DownloadApplication(VersionManagerApplication, State.m_VersionID, DownloadDirectory, pApplication) % "Failed to download application from version manager" % Auditor
			)
		;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % Auditor);
			fp_AddApplication_ApplyVersion(State, State.m_VersionID, VersionInfo);
		}

		State.m_SourcePath = DownloadDirectory;

		co_return {};
	}

	// Delete this operation's staging directory. Delete the entire root only when the caller owns it exclusively. This call blocks on file
	// I/O.
	void CAppManagerActor::fsp_CleanUpStagingDirectory(CStr const &_Directory, bool _bOwnsRoot)
	{
		if (_Directory.f_IsEmpty())
			return;

		try
		{
			CStr Root = CFile::fs_GetPath(_Directory);

			// Cleanup from a failed add can still be running when a later add removes the download root.
			if (_bOwnsRoot)
			{
				if (CFile::fs_FileExists(Root))
					CFile::fs_DeleteDirectoryRecursive(Root);

				return;
			}

			if (CFile::fs_FileExists(_Directory))
				CFile::fs_DeleteDirectoryRecursive(_Directory);

			// A retry or a new add after forced removal can reuse the root. Delete only this operation's subdirectory and remove the root
			// only if empty. A retry creating the root at the same time can still fail.
			if (CFile::fs_FileExists(Root) && CFile::fs_FindFiles(Root / "*", EFileAttrib_File | EFileAttrib_Directory).f_IsEmpty())
				CFile::fs_DeleteDirectory(Root);
		}
		catch (CExceptionFile const &_Exception)
		{
			[[maybe_unused]] auto &Exception = _Exception;
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up '{}': {}", _Directory, Exception);
		}
	}

	// Validate the destination and reserve it for the install. This lease blocks removal and contributes to the environment's idle waits
	// until it is released.
	auto CAppManagerActor::fp_AddApplication_ReserveInstall(TCSharedPointer<CAddApplicationState> _pState) -> TCFuture<CEnvironmentLease>
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		// Check access against the final environment because package metadata can supply a different value.
		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			co_await mp_pEnvironmentManager->f_CheckEnvironmentAccess(pApplication->m_Settings.m_LaunchEnvironment, State.m_Params.m_CallingHostInfo);
		}

		// Recheck the launch environment after applying package metadata. It can differ from the environment used to select the download
		// platform.
		if (auto *pEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment))
		{
			bool bAutomaticPlatform
				= State.m_Params.m_FromLocalFile.f_IsEmpty() && !State.m_bNullApplication && !(State.m_Params.m_Version && !State.m_Params.m_Version->m_Platform.f_IsEmpty())
			;
			CStr const &VersionPlatform = pApplication->m_LastInstalledVersion.m_Platform;
			CStr GuestPlatform = (*pEnvironment)->m_Settings.f_Traits().m_GuestPlatform;
			if (bAutomaticPlatform && VersionPlatform != GuestPlatform)
			{
				co_return Auditor.f_Exception
					(
						"Version for platform '{}' cannot launch in environment '{}', which runs '{}'. Specify the launch environment when adding the application."_f
						<< VersionPlatform
						<< pApplication->m_Settings.m_LaunchEnvironment
						<< GuestPlatform
					)
				;
			}
		}

		State.m_pRemoteStorageEnvironment = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplication);

		if (CStr Error = mp_pEnvironmentManager->f_CheckApplicationEncryptionStorage(*pApplication); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (CStr Error = mp_pEnvironmentManager->f_CheckParentApplicationStorage(pApplication->m_Settings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (State.m_pRemoteStorageEnvironment)
		{
			// The agent refuses other names. Packages are checked by the VersionManager, but an application without a package can have any name.
			if (!CVersionManager::fs_IsValidApplicationName(pApplication->m_Name))
				co_return Auditor.f_Exception(fg_Format("'{}' is not a valid name for an application in an environment", pApplication->m_Name));

			// Children keep the name of a removed parent, and their files are on the host
			for (auto *pApplications : {&mp_Applications, &mp_AddingApplications})
			{
				for (auto &pChild : *pApplications)
				{
					if (pChild->m_Settings.m_ParentApplication == pApplication->m_Name)
					{
						co_return Auditor.f_Exception
							(
								"Application '{}' has '{}' as its parent application, which therefore cannot keep its files in environment-managed storage"_f
								<< pChild->m_Name
								<< pApplication->m_Name
							)
						;
					}
				}
			}
		}

		if (CStr Sharing = mp_pEnvironmentManager->f_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

		if (CStr Sharing = fp_FindApplicationSharingDirectory(*pApplication); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the directory of application '{}'", pApplication->m_Name, Sharing));

		CEnvironmentLease PendingInstall;
		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			// Refuse installation once the distributed app is stopping because shutdown does not wait for all environment installs.
			if (mp_State.m_bStoppingApp)
				co_return Auditor.f_Exception("The AppManager is shutting down");

			State.m_pPendingInstallEnvironment = *mp_pEnvironmentManager->m_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment);
			PendingInstall = State.m_pPendingInstallEnvironment->f_HoldForInstall();
		}

		// An environment can already name an agent application that is added later. Check before the setup of the encryption, which can format the storage.
		if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentApplicationAccount(pApplication->m_Name, pApplication->m_Settings); !Error.f_IsEmpty())
		{
			// A download needs the storage before the settings of the version are known. Nothing else would close it for an application that isn't added.
			// Delete the download first, which is in that storage.
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [Directory = fg_Move(*State.m_pDownloadDirectory)]
						{
							fsp_CleanUpStagingDirectory(Directory, false);
						}
					)
				;
			}

			auto CloseResult = co_await pApplication->f_CloseEncryption(0).f_Wrap();
			if (!CloseResult)
				Auditor.f_Error(fg_Format("Failed to close the encrypted storage of application '{}': {}", pApplication->m_Name, CloseResult.f_GetExceptionStr()));

			co_return Auditor.f_Exception(Error);
		}

		mp_AddingApplicationsInStorage[pApplication->m_Name] = pApplication;

		if (!State.m_Params.m_FromLocalFile.f_IsEmpty())
		{
			if (mp_State.m_bStoppingApp && (!State.m_bNullApplication || !pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty()))
				co_return Auditor.f_Exception("The AppManager is shutting down");

			co_await (mp_pEnvironmentManager->f_ReleaseNewEncryptedStorage(pApplication) % Auditor);
			co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Setup, State.m_Params.m_bForceOverwriteEncryption) % Auditor);
		}

		co_return fg_Move(PendingInstall);
	}

	// The file systems of macOS and Windows usually ignore case, so applications whose names differ only in case would share a directory there and change
	// the owner of each other's files.
	CStr CAppManagerActor::fp_FindApplicationSharingDirectory(CApplication const &_Application)
	{
#ifndef DPlatformFamily_Linux
		if (mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(_Application))
			return {};

		CStr Directory = fg_AppManager_FoldFileName(_Application.f_GetDirectory());
		for (auto &pOther : mp_Applications)
		{
			if (mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pOther))
				continue;

			CStr OtherDirectory = pOther->f_GetDirectory();
			if (pOther->m_Name != _Application.m_Name && fg_AppManager_FoldFileName(OtherDirectory) == Directory)
				return pOther->m_Name;

			// The directory of a removed parent remains for its children
			auto &OtherParent = pOther->m_Settings.m_ParentApplication;
			if (!OtherParent.f_IsEmpty() && OtherParent != _Application.m_Name && fg_AppManager_FoldFileName(CFile::fs_GetPath(OtherDirectory)) == Directory)
				return OtherParent;
		}
#endif

		return {};
	}

	bool CAppManagerActor::fp_ApplicationExistsInState(CStr const &_Name) const
	{
		auto *pApplicationsState = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications");

		return pApplicationsState && pApplicationsState->f_GetMember(_Name);
	}

	// Recheck automatic updates after publishing the application. Its first matching version notification may have arrived before
	// AppManager could include it in update selection.
	void CAppManagerActor::fp_SubscribeAddedAgentDistribution(CApplication const &_Application)
	{
		if (_Application.f_AgentDistributionPlatform().f_IsEmpty())
			return;

		fp_VersionManagerSubscribePlatforms({_Application.m_LastInstalledVersion.m_Platform}) > [this](TCAsyncResult<void> &&_Result)
			{
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to subscribe to versions for the new agent distribution. {}", _Result.f_GetExceptionStr());

				fp_AutoUpdate_Update();
			}
		;
	}
}
