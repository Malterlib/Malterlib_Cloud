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

		if (!State.m_Params.m_bSettingsFromVersionInfo)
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

		// A download goes into the encrypted storage, so an add that downloads sets it up before the download
		co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Setup, State.m_Params.m_bForceOverwriteEncryption) % Auditor);

		auto CleanupDownload = g_BlockingActorSubscription / [pDownloadDirectory = State.m_pDownloadDirectory]
			{
				if (pDownloadDirectory->f_IsEmpty())
					return;

				try
				{
					CStr DownloadRoot = CFile::fs_GetPath(*pDownloadDirectory);
					if (CFile::fs_FileExists(DownloadRoot))
						CFile::fs_DeleteDirectoryRecursive(DownloadRoot);
				}
				catch (CExceptionFile const &_Exception)
				{
					[[maybe_unused]] auto &Exception = _Exception;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up version download: {}", Exception);
				}
			}
		;

		if (bDownload)
			co_await fp_AddApplication_Download(pState);
		else if (!State.m_Params.m_FromLocalFile.f_IsEmpty())
			co_await fp_AddApplication_ReadLocalPackage(pState);

#ifdef DPlatformFamily_Windows
		if (!pApplication->m_Settings.m_RunAsUser.f_IsEmpty() && pApplication->m_Settings.m_RunAsUserPassword.f_IsEmpty())
			pApplication->m_Settings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";
#endif
		State.m_Params.m_fOnInfo("Unpacking application");

		TCVector<CStr> Files = co_await fp_AddApplication_InstallOnHost(pState);

		if (fp_ApplicationExistsInState(pApplication->m_Name))
			co_return Auditor.f_Exception(fg_Format("Application with name '{}' already exists", pApplication->m_Name));

		if (CleanupDownload)
			co_await CleanupDownload->f_Destroy();

		pApplication->m_Files = fg_Move(Files);

		mp_Applications[pApplication->m_Name] = pApplication;
		Cleanup->f_Clear();

		auto InProgressScope = pApplication->f_SetInProgress("Add Application");
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		fp_OnApplicationAdded(pApplication);

		pApplication->m_LastInstalledVersionFinished = pApplication->m_LastInstalledVersion;
		pApplication->m_LastInstalledVersionInfoFinished = pApplication->m_LastInstalledVersionInfo;

		co_await (fp_UpdateApplicationJson(pApplication) % "Failed to save state" % Auditor);

		pApplication->m_bJustUpdated = true;
		CAppLaunchResult AppLaunchResult = co_await (fp_LaunchApp(pApplication, false) % "Failed to launch app. Will retry periodically" % Auditor);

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
		CStr FromLocalFile = State.m_Params.m_FromLocalFile;

		auto fApplyVersionInfo = [&](CStr const &_VersionInfoContents, CTime const &_VersionTime)
			{
				try
				{
					CEJsonSorted VersionInfoJson = CEJsonSorted::fs_FromString(_VersionInfoContents);

					CStr Application;
					CStr Version;
					CStr Configuration;
					CStr Platform;
					CEJsonSorted ExtraInfo;

					auto fApplySettings = [&](CEJsonSorted const &_Settings)
						{
							if (auto *pValue = _Settings.f_GetMember("Application", EJsonType_String))
								Application = pValue->f_String();
							if (auto *pValue = _Settings.f_GetMember("Version", EJsonType_String))
								Version = pValue->f_String();
							if (auto *pValue = _Settings.f_GetMember("Configuration", EJsonType_String))
								Configuration = pValue->f_String();
							if (auto *pValue = _Settings.f_GetMember("Platform", EJsonType_String))
								Platform = pValue->f_String();
							if (auto *pValue = _Settings.f_GetMember("ExtraInfo", EJsonType_Object))
								ExtraInfo = pValue->f_Object();
						}
					;

					fApplySettings(VersionInfoJson);

					if (Application.f_IsEmpty())
						DMibError("Application must be specified");
					if (Version.f_IsEmpty())
						DMibError("Version must be specified");

					if (!CVersionManager::fs_IsValidApplicationName(Application))
						DMibError("Application format is invalid");

					CVersionManager::CVersionIDAndPlatform VersionID;
					{
						CStr Error;
						if (!CVersionManager::fs_IsValidVersionIdentifier(Version, Error, &VersionID.m_VersionID))
							DMibError(fg_Format("Version identifier format is invalid: {}", Error));
					}

					if (!CVersionManager::fs_IsValidPlatform(Platform))
						DMibError("Invalid version platform format");

					VersionID.m_Platform = Platform;

					CVersionManager::CVersionInformation VersionInfo;
					VersionInfo.m_Configuration = Configuration;
					VersionInfo.m_ExtraInfo = ExtraInfo;
					VersionInfo.m_Time = _VersionTime;

					fp_AddApplication_ApplyVersion(State, VersionID, VersionInfo);

					pApplication->m_Settings.m_VersionManagerApplication = Application;
				}
				catch (CException const &_Exception)
				{
					State.m_Params.m_fOnInfo("Failed to parse version info from VersionInfo.json in package: {}"_f << _Exception);
				}
			}
		;

		if (State.m_Params.m_bSettingsFromVersionInfo && (FromLocalFile.f_EndsWith(".tar.gz") || FromLocalFile.f_EndsWith(".tar.zst") || FromLocalFile.f_EndsWith(".tar")))
		{
			auto &LaunchActor = mp_LaunchActors.f_Insert() = fg_Construct();
			CProcessLaunchActor::CSimpleLaunch Launch
				{
					mp_State.m_RootDirectory / "bin/bsdtar"
					,
					{
						"-xqOf"
						, FromLocalFile
						, "*VersionInfo.json"
					}
					, CFile::fs_GetPath(FromLocalFile)
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				}
			;

			auto &LaunchListActor = mp_LaunchActors.f_Insert() = fg_Construct();
			CProcessLaunchActor::CSimpleLaunch LaunchList
				{
					mp_State.m_RootDirectory / "bin/bsdtar"
					,
					{
						"-tvvf"
						, FromLocalFile
					}
					, CFile::fs_GetPath(FromLocalFile)
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				}
			;

			auto [LaunchResult, LaunchListResult] = co_await
				(
					LaunchActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(Launch)) + LaunchListActor(&CProcessLaunchActor::f_LaunchSimple, fg_Move(LaunchList))
				)
				.f_Wrap()
			;

			if (!LaunchResult)
				State.m_Params.m_fOnInfo("Failed to extract version info from package: {}"_f << LaunchResult.f_GetExceptionStr());

			if (!LaunchListResult)
				State.m_Params.m_fOnInfo("Failed to extract version time from package: {}"_f << LaunchListResult.f_GetExceptionStr());

			auto fGetVersionTime = [&]() -> CTime
				{
					if (!LaunchListResult)
						return {};

					auto ListStr = (*LaunchListResult).f_GetStdOut();
					CTime Newest;
					for (auto &Line : ListStr.f_SplitLine<true>())
					{
						ch8 const *pParse = Line.f_GetStr();

						auto fParseField = [&]() -> CStr
							{
								ch8 const *pStart = pParse;
								fg_ParseNonWhiteSpaceAndSeparators(pParse, "");
								CStr Field(pStart, pParse - pStart);
								fg_ParseWhiteSpace(pParse);
								return Field;
							}
						;

						fParseField(); // Permissions
						fParseField(); // ?
						fParseField(); // User
						fParseField(); // Group
						fParseField(); // Size

						CStr UnixSeconds = fParseField();
						CStr NanoSeconds = fParseField();

						auto FileTime = CTimeConvert::fs_FromUnixSeconds(UnixSeconds.f_ToInt(int64(0)));
						FileTime.f_SetFraction(fp64(NanoSeconds.f_ToInt(int32(0))) / fp64(1'000'000'000.0));

						if (!Newest.f_IsValid() || FileTime > Newest)
							Newest = FileTime;
					}

					return CTimeConvert::fs_FromUnixMilliseconds(CTimeConvert(Newest).f_UnixMilliseconds());
				}
			;

			if (LaunchResult)
				fApplyVersionInfo(LaunchResult->f_GetStdOut(), fGetVersionTime());
		}
		else
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			auto [VersionInfoContents, VersionTime] = co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [FromLocalFile]
					{
						if (!CFile::fs_FileExists(FromLocalFile, EFileAttrib_Directory))
							return fg_Tuple(CStr{}, CTime{});

						CStr VersionInfoFile;

						if (CFile::fs_FileExists(FromLocalFile / "VersionInfo.json", EFileAttrib_Directory))
							VersionInfoFile = FromLocalFile / "VersionInfo.json";
						else
						{
							auto Files = CFile::fs_FindFiles(FromLocalFile / "*VersionInfo.json");

							if (Files.f_GetLen() != 1)
								return fg_Tuple(CStr{}, CTime{});

							VersionInfoFile = Files[0];
						}

						return fg_Tuple(CFile::fs_ReadStringFromFile(VersionInfoFile, true), CFile::fs_GetWriteTime(VersionInfoFile));
					}
					% "Failed to unpack application"
					% Auditor
				)
			;

			if (!VersionInfoContents.f_IsEmpty())
				fApplyVersionInfo(VersionInfoContents, VersionTime);
		}

		State.m_SourcePath = FromLocalFile;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_AddApplication_Download(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;
		CStr VersionManagerApplication = State.m_Params.m_Settings.m_VersionManagerApplication;

		CStr DownloadDirectoryRoot = pApplication->f_GetDirectory() / "TempVersionDownload";
		CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();

		State.m_Params.m_fOnInfo(fg_Format("Downloading version '{}' from version managers", State.m_VersionID));
		auto VersionInfo = co_await
			(
				fp_DownloadApplication(VersionManagerApplication, State.m_VersionID, DownloadDirectory) % "Failed to download application from version manager" % Auditor
			)
		;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % Auditor);
			fp_AddApplication_ApplyVersion(State, State.m_VersionID, VersionInfo);
		}

		*State.m_pDownloadDirectory = DownloadDirectory;
		State.m_SourcePath = DownloadDirectory;

		co_return {};
	}

	bool CAppManagerActor::fp_ApplicationExistsInState(CStr const &_Name) const
	{
		auto *pApplicationsState = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications");

		return pApplicationsState && pApplicationsState->f_GetMember(_Name);
	}
}
