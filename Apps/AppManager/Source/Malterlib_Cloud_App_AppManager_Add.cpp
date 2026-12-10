// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/File/FileBeneath>

#include "Malterlib_Cloud_App_AppManager.h"

#ifdef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/WindowsFilePath>
#endif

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

		co_return co_await m_pThis->fp_AddApplication
			(
				_Name
				, ApplicationSettings
				, ChangedSettings
				, _Add.m_bForceOverwriteEncryption
				, _Add.m_bForceInstall
				, _Add.m_bSettingsFromVersionInfo
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Add: {}", _Info);
				}
				, CStr()
				, _Add.m_Version
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnableSelfUpdate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		bool bFromFile = _Params["FromFile"].f_Boolean();
		auto CallingHostInfo = fg_GetCallingHostInfo();

		// Access to the named application is required before reading the caller's host path. If the package identifies another platform's agent,
		// check access to that application too.
		{
			auto Auditor = f_Auditor({}, CallingHostInfo);

			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
			Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationAdd"}};

			auto fAddApplicationPermission = [&](CStr const &_Name)
				{
					Permissions[CStr("App/{}"_f << _Name)] =
						{
							CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)
						}
					;
				}
			;

			if (bFromFile && !_Params["Package"].f_AsString().f_IsEmpty())
				fAddApplicationPermission(_Params["Name"].f_String());

			if (auto *pPlatforms = _Params.f_GetMember("AgentPlatforms"))
			{
				for (auto &Platform : pPlatforms->f_Array())
				{
					CStr const &Entry = Platform.f_String();
					auto iEquals = Entry.f_Find("=");
					if (iEquals >= 0)
						fAddApplicationPermission("SelfUpdate.{}"_f << Entry.f_Left(iEquals));
				}
			}

			NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
				(
					mp_Permissions.f_HasPermissions("Enable self update in AppManager", Permissions, CallingHostInfo) % "Permission denied enabling self update" % Auditor
				)
			;

			for (auto &bHasPermission : HasPermissions)
			{
				if (!bHasPermission)
				{
					auto &Key = HasPermissions.fs_GetKey(bHasPermission);
					co_return Auditor.f_AccessDenied(CStr("(Enable self update, {})"_f << Key), Permissions[Key]);
				}
			}
		}

		// With --from-file the package is read for its platform, also when the host source is installed. Agent platforms given as
		// <Platform>=<Path> install from their files without --from-file, which extends an installation without a host package.
		CStr DetectedPlatform;
		if (bFromFile)
		{
			CStr Package = _Params["Package"].f_AsString();
			if (!Package.f_IsEmpty())
			{
				CStr FromLocalFile = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(Package, mp_State.m_RootDirectory));

				auto PackageInfo = co_await (fp_ReadPackageVersionInfo(FromLocalFile) % "Failed to read version info from package");
				DetectedPlatform = PackageInfo.m_VersionID.m_Platform;
			}
		}

		bool bPackageIsAgent = bFromFile && !DetectedPlatform.f_IsEmpty() && DetectedPlatform != DMalterlibCloudPlatform;

		struct CAgentPlatform
		{
			CStr m_Platform;
			CStr m_LocalPath;
		};

		TCVector<CAgentPlatform> AgentPlatforms;
		if (auto *pPlatforms = _Params.f_GetMember("AgentPlatforms"))
		{
			for (auto &Platform : pPlatforms->f_Array())
			{
				CAgentPlatform AgentPlatform;
				AgentPlatform.m_Platform = Platform.f_String();

				auto iEquals = AgentPlatform.m_Platform.f_Find("=");
				if (iEquals >= 0)
				{
					AgentPlatform.m_LocalPath = AgentPlatform.m_Platform.f_Extract(iEquals + 1);
					AgentPlatform.m_Platform = AgentPlatform.m_Platform.f_Left(iEquals);
				}

				if (bPackageIsAgent && AgentPlatform.m_LocalPath.f_IsEmpty() && AgentPlatform.m_Platform == DetectedPlatform)
					continue;

				// A second copy for the host platform could shadow the self-update source used as the host agent. With only the host platform, the
				// command adds the self-update source alone, which reports an existing one as a duplicate.
				if (AgentPlatform.m_Platform == DMalterlibCloudPlatform)
					continue;

				if (AgentPlatform.m_LocalPath.f_IsEmpty() && bFromFile)
				{
					co_return DMibErrorInstance
						(
							"Agent platform '{}' needs a local file or directory when using --from-file. "
							"Specify it as <Platform>=<Path>, for example {}=/opt/Deploy/AppManager_Linux_arm64."_f
							<< AgentPlatform.m_Platform
							<< AgentPlatform.m_Platform
						)
					;
				}

				AgentPlatforms.f_Insert(fg_Move(AgentPlatform));
			}
		}

		// The declared platform selects the agent application. Reject a local package with metadata for another platform before installing
		// anything.
		for (auto &AgentPlatform : AgentPlatforms)
		{
			if (AgentPlatform.m_LocalPath.f_IsEmpty())
				continue;

			auto PackageInfo = co_await
				(
					fp_ReadPackageVersionInfo(CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(AgentPlatform.m_LocalPath, mp_State.m_RootDirectory)))
					% CStr("Failed to read the version info of the package '{}' for agent platform '{}'"_f << AgentPlatform.m_LocalPath << AgentPlatform.m_Platform)
				)
			;

			// The add reopens the input. The operator and the host file they supply are trusted.
			if (PackageInfo.m_VersionID.m_Platform != AgentPlatform.m_Platform)
			{
				co_return DMibErrorInstance
					(
						"The package '{}' for agent platform '{}' is for platform '{}'"_f << AgentPlatform.m_LocalPath << AgentPlatform.m_Platform << PackageInfo.m_VersionID.m_Platform
					)
				;
			}
		}

		// The host source is found by the name the command gives, so an operator who named it differently gives that name again.
		CStr MainName = bPackageIsAgent ? CStr("SelfUpdate.{}"_f << DetectedPlatform) : _Params["Name"].f_String();

		// Keep existing self-update sources and agent distributions so the command can extend an installation or resume after interruption.
		// An entry counts as installed once its add registered it, while it saves its state, and while a removal of it waits: administrators
		// don't enable a distribution that they are removing or adding at the same time. Check that existing entries have the expected roles and
		// platforms. Application names don't differ only in case, so the exact match
		// also finds an application that uses the same directory on a case-insensitive filesystem.
		auto fIsInstalled = [&](CStr const &_Name, CStr const &_AgentPlatform, CStr &o_Error)
			{
				auto *pApplication = mp_Applications.f_FindEqual(_Name);
				if (!pApplication)
					return false;

				if (!_AgentPlatform.f_IsEmpty() && (*pApplication)->f_AgentDistributionPlatform() != _AgentPlatform)
				{
					o_Error = "Application '{}' is installed, but isn't the agent distribution for platform '{}'"_f << _Name << _AgentPlatform;
					return true;
				}

				if (_AgentPlatform.f_IsEmpty() && !(*pApplication)->m_Settings.m_bSelfUpdateSource)
				{
					o_Error = "Application '{}' is installed, but isn't the self update source"_f << _Name;
					return true;
				}

				*_pCommandLine += "Application '{}' is already installed\n"_f << _Name;
				return true;
			}
		;

		// Reporting which applications are installed requires access to each of them.
		if (!AgentPlatforms.f_IsEmpty() || bPackageIsAgent)
		{
			auto Auditor = f_Auditor({}, CallingHostInfo);

			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
			// A concurrent request can add a missing application while an add below is suspended.
			auto fAddInstalledPermission = [&](CStr const &_Name)
				{
					Permissions[_Name] =
						{
							CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)
						}
					;
				}
			;

			fAddInstalledPermission(MainName);
			for (auto &AgentPlatform : AgentPlatforms)
				fAddInstalledPermission("SelfUpdate.{}"_f << AgentPlatform.m_Platform);

			if (!Permissions.f_IsEmpty())
			{
				NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
					(
						mp_Permissions.f_HasPermissions("Enable self update in AppManager", Permissions, CallingHostInfo) % "Permission denied enabling self update" % Auditor
					)
				;

				for (auto &bHasPermission : HasPermissions)
				{
					if (!bHasPermission)
					{
						auto &Key = HasPermissions.fs_GetKey(bHasPermission);
						co_return Auditor.f_AccessDenied(CStr("(Enable self update, App/{})"_f << Key), Permissions[Key]);
					}
				}
			}
		}

		// The distribution has no launch environment, so any update script would execute on the host.
		auto fRemoveUpdateScripts = [](CEJsonSorted &o_Params)
			{
				for (auto *pScript : {"UpdateScript_PreUpdate", "UpdateScript_PostUpdate", "UpdateScript_PostLaunch", "UpdateScript_OnError"})
				{
					if (o_Params.f_GetMember(pScript))
						o_Params.f_RemoveMember(pScript);
				}
			}
		;

		// Add agent distributions before the host source can trigger a self-update and restart the AppManager. The directory of an agent
		// distribution that isn't installed holds only files of an earlier add of it, like one that a restart interrupted, so the add replaces
		// them. Agent distributions keep the update group and source of the host's self-update, whose coordination their host takes part in.
		for (auto &AgentPlatform : AgentPlatforms)
		{
			CStr InstalledError;
			if (fIsInstalled(CStr("SelfUpdate.{}"_f << AgentPlatform.m_Platform), AgentPlatform.m_Platform, InstalledError))
			{
				if (!InstalledError.f_IsEmpty())
					co_return DMibErrorInstance(InstalledError);

				continue;
			}

			CEJsonSorted PlatformParams = _Params;
			PlatformParams["Name"] = "SelfUpdate.{}"_f << AgentPlatform.m_Platform;
			PlatformParams["VersionManagerPlatform"] = AgentPlatform.m_Platform;
			PlatformParams["SelfUpdateSource"] = false;
			PlatformParams["SettingsFromVersionInfo"] = false;
			PlatformParams["ForceInstall"] = true;
			fRemoveUpdateScripts(PlatformParams);

			if (!AgentPlatform.m_LocalPath.f_IsEmpty())
			{
				PlatformParams["FromFile"] = true;
				PlatformParams["Package"] = AgentPlatform.m_LocalPath;
			}

			uint32 PlatformStatus = co_await fp_CommandLine_AddApplication(fg_Move(PlatformParams), _pCommandLine);
			if (PlatformStatus != 0)
				co_return PlatformStatus;
		}

		if (!AgentPlatforms.f_IsEmpty() || bPackageIsAgent)
		{
			CStr InstalledError;
			if (fIsInstalled(MainName, bPackageIsAgent ? DetectedPlatform : CStr(), InstalledError))
			{
				if (!InstalledError.f_IsEmpty())
					co_return DMibErrorInstance(InstalledError);

				co_return 0;
			}
		}

		// A restart that interrupts the add of the host source after unpacking leaves its files, which a retry replaces with --force-install, as
		// on master.
		uint32 Status;
		if (bPackageIsAgent)
		{
			CEJsonSorted AgentParams = _Params;
			AgentParams["Name"] = "SelfUpdate.{}"_f << DetectedPlatform;
			AgentParams["VersionManagerPlatform"] = DetectedPlatform;
			AgentParams["SelfUpdateSource"] = false;
			AgentParams["SettingsFromVersionInfo"] = false;
			AgentParams["ForceInstall"] = true;
			fRemoveUpdateScripts(AgentParams);

			Status = co_await fp_CommandLine_AddApplication(fg_Move(AgentParams), _pCommandLine);
		}
		else
			Status = co_await fp_CommandLine_AddApplication(_Params, _pCommandLine);

		co_return Status;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_AddApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		CStr Name = _Params["Name"].f_String();
		bool bForceOverwrite = _Params["ForceOverwrite"].f_Boolean();
		bool bForceInstall = _Params["ForceInstall"].f_Boolean();

		EApplicationSetting ChangedSettings = EApplicationSetting_None;
		CApplicationSettings Settings;
		{
			CStr Error;
			if (!Settings.f_ParseSettings(_Params, ChangedSettings, Error, true))
				co_return DMibErrorInstance(Error);
		}

		CStr Version;
		if (auto *pValue = _Params.f_GetMember("Version"))
			Version = pValue->f_String();

		bool bNullPackage = _Params["Package"].f_Type() == EJsonType_Null;

		CStr Package;
		if (!bNullPackage)
			Package = _Params["Package"].f_String();

		if (Package.f_IsEmpty() && !bNullPackage)
			co_return DMibErrorInstance("You have to specify a package");

		bool bFromFile = _Params["FromFile"].f_Boolean();

		if (bFromFile && bNullPackage)
			co_return DMibErrorInstance("You cannot specify from file when installing will null package");

		if (Name.f_IsEmpty())
		{
			if (bFromFile || bNullPackage)
				co_return DMibErrorInstance("You have to specify application name");
			else
				Name = Package;
		}

		bool bSettingsFromVersionInfo = _Params["SettingsFromVersionInfo"].f_Boolean();

		CStr Platform;
		TCOptional<CVersionManager::CVersionIDAndPlatform> VersionID;

		if (!bFromFile && !bNullPackage)
		{
			CVersionManager::CVersionIDAndPlatform VersionIDTemp;
			if (auto *pValue = _Params.f_GetMember("VersionManagerPlatform"))
			{
				VersionIDTemp.m_Platform = pValue->f_String();
				VersionID = VersionIDTemp;
			}
			if (!Version.f_IsEmpty())
			{
				CStr Error;
				if (!CVersionManager::fs_IsValidVersionIdentifier(Version, Error, &VersionIDTemp.m_VersionID))
					co_return DMibErrorInstance(fg_Format("Invalid version format: {}", Error));
				VersionID = VersionIDTemp;
			}
			Settings.m_VersionManagerApplication = Package;
		}
		else if (!bNullPackage)
			Package = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(Package, mp_State.m_RootDirectory));

		auto Result = co_await fp_AddApplication
			(
				Name
				, Settings
				, ChangedSettings
				, bForceOverwrite
				, bForceInstall
				, bSettingsFromVersionInfo
				, [=](CStr const &_Info)
				{
					*_pCommandLine += _Info + DMibNewLine;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Add: {}", _Info);
				}
				, bFromFile ? Package : CStr()
				, VersionID
				, CallingHostInfo
			)
			.f_Wrap()
		;

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	auto CAppManagerActor::fp_AddApplication
		(
			NStr::CStr _Name
			, CApplicationSettings _Settings
			, EApplicationSetting _ChangedSettings
			, bool _bForceOverwrite
			, bool _bForceInstall
			, bool _bSettingsFromVersionInfo
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CStr _FromLocalFile
			, TCOptional<CVersionManager::CVersionIDAndPlatform> _Version
			, CCallingHostInfo _CallingHostInfo
		)
		-> TCFuture<void>
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationAdd"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};
		if (!_Settings.m_VersionManagerApplication.f_IsEmpty())
			Permissions["Version"] = {{"AppManager/VersionAppAll", fg_Format("AppManager/VersionApp/{}", _Settings.m_VersionManagerApplication)}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Add application to AppManager", Permissions, _CallingHostInfo) % "Permission denied adding application" % Auditor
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

		TCSharedPointer<CApplication> pApplication = fg_Construct(_Name, this);

		bool bNullApplication = _FromLocalFile.f_IsEmpty() && _Settings.m_VersionManagerApplication.f_IsEmpty();

		if (!_bSettingsFromVersionInfo)
		{
			CStr Error;
			if (!_Settings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		pApplication->m_Settings = _Settings;

		CStr VersionManagerApplication = _Settings.m_VersionManagerApplication;

		CVersionManager::CVersionIDAndPlatform VersionID;

		if (_FromLocalFile.f_IsEmpty() && !bNullApplication)
		{
			CStr Platform = DMalterlibCloudPlatform;
			if (auto *pEnvironment = mp_Environments.f_FindEqual(_Settings.m_LaunchEnvironment))
				Platform = fsp_GetEnvironmentGuestPlatform((*pEnvironment)->m_Settings.m_Type);
			if (_Version && !_Version->m_Platform.f_IsEmpty())
				Platform = _Version->m_Platform;
			if (!CVersionManager::fs_IsValidPlatform(Platform))
				co_return Auditor.f_Exception("Invalid platform format");

			bool bExplicitVersion = _Version && _Version->m_VersionID.f_IsValid();

			// The version manager omits applications for platforms outside its subscription.
			if (!bExplicitVersion && mp_KnownPlatforms(Platform).f_WasCreated())
				co_await fp_VersionManagerResubscribeAll();

			auto *pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(VersionManagerApplication);

			// A concurrent add can make the platform known before its resubscription lists an application published only for that platform.
			bool bListedPlatformVersions = false;
			if (!pVersionManagerApplication && !_Version)
			{
				co_await fp_VersionManagerListPlatformVersions(VersionManagerApplication, Platform);
				bListedPlatformVersions = true;
				pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(VersionManagerApplication);
			}

			if (pVersionManagerApplication || _Version)
			{
				if (bExplicitVersion)
				{
					VersionID.m_Platform = Platform;
					VersionID.m_VersionID = _Version->m_VersionID;
				}
				else
				{
					CStr Error;
					CVersionManager::CVersionInformation VersionInfo;
					bool bNewestUnconditionalVersionChanged = false;
					auto fFindVersion = [&]
						{
							return CAppManagerActor::fp_FindVersion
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
						}
					;

					// A subscription can omit the newest version for a specific platform because it selects across all platforms.
					bool bAgentDistribution = !pApplication->m_Settings.m_bSelfUpdateSource && pApplication->m_Name.f_StartsWith("SelfUpdate.");
					if (bAgentDistribution && !bListedPlatformVersions)
					{
						co_await fp_VersionManagerListPlatformVersions(VersionManagerApplication, Platform);
						bListedPlatformVersions = true;
					}

					// The versions are listed once. A full resend that replaces them with the subscription's while the add waits for another
					// listing can leave the add without a suitable version; the add fails and can be run again.
					VersionID = fFindVersion();
					if (!VersionID.f_IsValid() && !bListedPlatformVersions)
					{
						co_await fp_VersionManagerListPlatformVersions(VersionManagerApplication, Platform);
						VersionID = fFindVersion();
					}

					if (!VersionID.f_IsValid())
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
		}

		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = fp_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		// For environment-managed storage, the host stages the package and the agent applies it in the application directory.
		auto pRemoteStorageEnvironment = fp_ApplicationRemoteStorageEnvironment(*pApplication);

		// Host-side application encryption cannot protect files managed by the guest. The environment's encrypted parent can protect its
		// storage.
		auto fCheckEncryptionStorage = [&]() -> CStr
			{
				if (pRemoteStorageEnvironment && !pApplication->m_Settings.m_EncryptionStorage.f_IsEmpty())
				{
					return "Applications in environment-managed storage cannot have encryption storage of their own. Give environment '{}' an encrypted parent "
						"application instead."_f
						<< pRemoteStorageEnvironment->m_Name
					;
				}

				return {};
			}
		;

		if (CStr Error = fCheckEncryptionStorage(); !Error.f_IsEmpty())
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

		// The backup of the parent application reads its children as it starts, and leaves out the staging directory of an archive add of each.
		// The add of a child restarts it once: before it extracts an archive, or after the application is added. A failed add that restarted it
		// restarts it again once the child and its staging directory are deleted, so the backup no longer leaves out that directory of the parent.
		TCSharedPointer<bool> pParentBackupRestarted = fg_Construct(false);

		auto Cleanup = g_OnScopeExitActor / [this, pApplication, pParentBackupRestarted]
			{
				pApplication->f_Delete();

				if (!*pParentBackupRestarted)
					return;

				if (auto *pParent = mp_Applications.f_FindEqual(pApplication->m_Settings.m_ParentApplication))
				{
					fp_RestartApplicationBackup(*pParent)
						> fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart the backup of application '{}'"_f << pApplication->m_Settings.m_ParentApplication)
					;
				}
			}
		;

		if (auto *pApplicationsState = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications"))
		{
			if (pApplicationsState->f_GetMember(pApplication->m_Name))
				co_return Auditor.f_Exception(fg_Format("Application with name '{}' already exists", pApplication->m_Name));
		}

		// Concurrent adds of the same name would share application and staging directories.
		if (mp_AddingApplicationNames.f_FindEqual(pApplication->m_Name))
			co_return Auditor.f_Exception(fg_Format("Application with name '{}' is already being added", pApplication->m_Name));

		mp_AddingApplicationNames[pApplication->m_Name];
		auto AddingScope = g_OnScopeExit / [this, Name = pApplication->m_Name]
			{
				mp_AddingApplicationNames.f_Remove(Name);
				mp_AddingApplicationsInStorage.f_Remove(Name);
			}
		;

		auto Directory = pApplication->f_GetDirectory();

		auto fApplyVersion = [&](CVersionManager::CVersionIDAndPlatform const &_VersionID, CVersionManager::CVersionInformation const &_VersionInfo)
			{
				if (_bSettingsFromVersionInfo)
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

					// Reapply settings specified coming into this function
					NewSettings.f_ApplySettings(_ChangedSettings, pApplication->m_Settings);

					CStr Error;
					if (!NewSettings.f_Validate(Error))
						DMibError(Error);

					pApplication->m_Settings = NewSettings;
				}

				pApplication->m_LastInstalledVersion = _VersionID;
				pApplication->m_LastInstalledVersionInfo = _VersionInfo;
				pApplication->m_LastTriedInstalledVersion = _VersionID;
				pApplication->m_LastTriedInstalledVersionInfo = _VersionInfo;

				if (mp_KnownPlatforms(_VersionID.m_Platform).f_WasCreated())
					fp_VersionManagerResubscribeAll().f_DiscardResult();
			}
		;

		// A local package is read, and its settings are applied and validated, before the encryption is set up, which a failed add would leave
		// mounted.
		if (!_FromLocalFile.f_IsEmpty())
		{
			auto PackageInfo = co_await (fp_ReadPackageVersionInfo(_FromLocalFile, _Settings.m_UpdateTags) % "Failed to read version info from package" % Auditor);

			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to apply version info from package" % Auditor);
				fApplyVersion(PackageInfo.m_VersionID, PackageInfo.m_VersionInfo);
			}

			// Without package settings, leave the update source unset to prevent the version manager from replacing the local package. An agent
			// distribution always uses the source in its metadata.
			bool bTakeUpdateSource = _bSettingsFromVersionInfo || !pApplication->f_AgentDistributionPlatform().f_IsEmpty();

			// A version manager application named by the package requires the same access as one named by the caller.
			if (bTakeUpdateSource && PackageInfo.m_Application != _Settings.m_VersionManagerApplication)
			{
				NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> VersionPermissions;
				VersionPermissions["Version"] = {{"AppManager/VersionAppAll", fg_Format("AppManager/VersionApp/{}", PackageInfo.m_Application)}};

				NContainer::TCMap<NStr::CStr, bool> HasVersionPermissions = co_await
					(
						mp_Permissions.f_HasPermissions("Add application to AppManager", VersionPermissions, _CallingHostInfo) % "Permission denied adding application" % Auditor
					)
				;

				if (!HasVersionPermissions["Version"])
					co_return Auditor.f_AccessDenied("(Application add, version application of the package)", VersionPermissions["Version"]);
			}

			if (bTakeUpdateSource)
				pApplication->m_Settings.m_VersionManagerApplication = PackageInfo.m_Application;
		}

		// The settings of a local package are final, so its add sets up the encryption after the checks of the final settings below. A download
		// goes into the encrypted storage, so an add that downloads sets it up before the download.
		if (_FromLocalFile.f_IsEmpty())
		{
			// The download goes into the storage of a container or VM environment and pins the environment until it ends, so access to the
			// environment is checked before. The checks of the environment and its storage below come after this suspension. The final check
			// below covers an environment that the package selects.
			if (pRemoteStorageEnvironment)
				co_await fp_CheckEnvironmentAccess(pRemoteStorageEnvironment->m_Name, _CallingHostInfo);

			// Shutdown refuses version downloads and stops environments, so an add that downloads or launches in an environment is refused during
			// shutdown before it sets up encryption that the refusal would leave mounted. Shutdown also closes only the encrypted storage of the
			// applications it collected when it began, so an add that sets up encrypted storage is refused too.
			if
			(
				(mp_bStoppingApp || mp_State.m_bStoppingApp)
				&& (!bNullApplication || !pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty() || !pApplication->m_Settings.m_EncryptionStorage.f_IsEmpty())
			)
			{
				co_return Auditor.f_Exception("The AppManager is shutting down");
			}

			co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Setup, _bForceOverwrite) % Auditor);
		}

		TCSharedPointer<CStr> pDeletePath = fg_Construct();
		TCSharedPointer<bool> pAddSucceeded = fg_Construct(false);
		CStr SourcePath;

		auto CleanupDownload = g_BlockingActorSubscription / [pDeletePath, pAddSucceeded]
			{
				if (!*pDeletePath)
					return;

				try
				{
					CStr DownloadRoot = CFile::fs_GetPath(*pDeletePath);

					// A successful add still holds the name of the application, so no other add downloads into the root, which can also hold
					// the download of an earlier add that a restart interrupted. The cleanup of a failed add that still runs as a retry succeeds
					// can make this deletion fail, which is logged; the next downloaded update removes the download root with its own download.
					if (*pAddSucceeded)
					{
						if (CFile::fs_FileExists(DownloadRoot))
							CFile::fs_DeleteDirectoryRecursive(DownloadRoot);

						return;
					}

					if (CFile::fs_FileExists(*pDeletePath))
						CFile::fs_DeleteDirectoryRecursive(*pDeletePath);

					// The name of the application is free again before the cleanup of a failed add runs, so a retry of the add can download into
					// the root meanwhile. The root is removed only when it is empty. A retry that starts right as the root is removed fails and
					// can be run again: administrators retry a failed add after it reported its failure.
					if (CFile::fs_FileExists(DownloadRoot) && CFile::fs_FindFiles(DownloadRoot / "*", EFileAttrib_File | EFileAttrib_Directory).f_IsEmpty())
						CFile::fs_DeleteDirectory(DownloadRoot);
				}
				catch (CExceptionFile const &_Exception)
				{
					[[maybe_unused]] auto &Exception = _Exception;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up version download: {}", Exception);
				}
			}
		;

		if (!_FromLocalFile.f_IsEmpty())
			SourcePath = _FromLocalFile;
		else if (!bNullApplication)
		{
			// Reserve the storage name before the download suspends. A concurrent add with different casing could share the download root on a
			// case-insensitive filesystem and lose it if this add fails.
			if (CStr Sharing = fp_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
				co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

			if (pRemoteStorageEnvironment)
			{
				if (CStr Error = fp_CheckEnvironmentStagingStorage(*pRemoteStorageEnvironment); !Error.f_IsEmpty())
					co_return Auditor.f_Exception(Error);

				mp_AddingApplicationsInStorage[pApplication->m_Name] = pApplication;
			}

			CStr DownloadDirectoryRoot;
			if (pRemoteStorageEnvironment)
				DownloadDirectoryRoot = fp_GetEnvironmentStorageDirectory(*pRemoteStorageEnvironment) / ".AppStage" / pApplication->m_Name / "Download";
			else
				DownloadDirectoryRoot = Directory / "TempVersionDownload";
			CStr DownloadDirectory = DownloadDirectoryRoot / fg_FastRandomID();

			// A download that fails or is refused, like one of a version without a time, leaves no files behind.
			*pDeletePath = DownloadDirectory;

			// The close of encrypted storage waits for the download into the environment storage, whose writes resolve their paths by name.
			TCSharedPointer<CEnvironment> pDownloadStagingEnvironment;
			auto EndDownloadStaging = g_OnScopeExit / [&pDownloadStagingEnvironment]
				{
					if (pDownloadStagingEnvironment)
						fg_Exchange(pDownloadStagingEnvironment, nullptr)->f_EndHostStaging();
				}
			;

			if (pRemoteStorageEnvironment)
			{
				// The pin also keeps the environment from being removed until the download ends, since closing encryption only waits for the
				// stagings of the environments that exist. The setup of the encryption above can suspend while a removal starts.
				auto *pCurrentEnvironment = mp_Environments.f_FindEqual(pRemoteStorageEnvironment->m_Name);
				if (!pCurrentEnvironment || *pCurrentEnvironment != pRemoteStorageEnvironment)
					co_return Auditor.f_Exception(fg_Format("Launch environment '{}' is being removed", pRemoteStorageEnvironment->m_Name));

				if (CStr Error = fp_CheckEnvironmentAcceptsApplications(pRemoteStorageEnvironment->m_Name); !Error.f_IsEmpty())
					co_return Auditor.f_Exception(Error);

				pDownloadStagingEnvironment = pRemoteStorageEnvironment;
				++pDownloadStagingEnvironment->m_nHostStagings;
			}

			_fOnInfo(fg_Format("Downloading version '{}' from version managers", VersionID));
			auto VersionInfo = co_await (fp_DownloadApplication(VersionManagerApplication, VersionID, DownloadDirectory) % "Failed to download application from version manager" % Auditor);
			{
				auto CaptureScope = co_await (g_CaptureExceptions % Auditor);
				fApplyVersion(VersionID, VersionInfo);
			}

			SourcePath = DownloadDirectory;
		}

		// Recheck the launch environment and access after applying package settings because the package can select a different environment.
		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = fp_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			co_await fp_CheckEnvironmentAccess(pApplication->m_Settings.m_LaunchEnvironment, _CallingHostInfo);
		}

		// The package can select a different launch environment after automatic platform selection.
		if (auto *pEnvironment = mp_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment))
		{
			bool bAutomaticPlatform = _FromLocalFile.f_IsEmpty() && !bNullApplication && !(_Version && !_Version->m_Platform.f_IsEmpty());
			CStr const &VersionPlatform = pApplication->m_LastInstalledVersion.m_Platform;
			CStr GuestPlatform = fsp_GetEnvironmentGuestPlatform((*pEnvironment)->m_Settings.m_Type);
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

		pRemoteStorageEnvironment = fp_ApplicationRemoteStorageEnvironment(*pApplication);

		if (CStr Error = fCheckEncryptionStorage(); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (CStr Error = fp_CheckParentApplicationStorage(pApplication->m_Settings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (CStr Sharing = fp_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

		// Include the pending install in idle waits and reject environment removal until the application is added. The reservation comes before
		// the encryption setup suspends, so the environment that the checks above validated is the one the install goes into.
		TCSharedPointer<CEnvironment> pPendingInstallEnvironment;
		if (!pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = fp_CheckEnvironmentAcceptsApplications(pApplication->m_Settings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			// Shutdown stops the environments without waiting for the installs in them. The distributed app marks the shutdown before the
			// AppManager does, and a local package sets up its encryption below.
			if (mp_bStoppingApp || mp_State.m_bStoppingApp)
				co_return Auditor.f_Exception("The AppManager is shutting down");

			pPendingInstallEnvironment = *mp_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment);
			++pPendingInstallEnvironment->m_nPendingInstalls;
		}

		auto PendingInstall = g_OnScopeExit / [pPendingInstallEnvironment]
			{
				if (pPendingInstallEnvironment)
					--pPendingInstallEnvironment->m_nPendingInstalls;
			}
		;

		if (!_FromLocalFile.f_IsEmpty())
		{
			// Shutdown aborts the extraction of a package, so a local package is refused during shutdown before it sets up encryption that the
			// refusal would leave mounted, also for an application without a launch environment.
			if ((mp_bStoppingApp || mp_State.m_bStoppingApp) && (!bNullApplication || !pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty()))
				co_return Auditor.f_Exception("The AppManager is shutting down");

			co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Setup, _bForceOverwrite) % Auditor);
		}

		mp_AddingApplicationsInStorage[pApplication->m_Name] = pApplication;

#ifdef DPlatformFamily_Windows
		if (!pApplication->m_Settings.m_RunAsUser.f_IsEmpty() && pApplication->m_Settings.m_RunAsUserPassword.f_IsEmpty())
			pApplication->m_Settings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";

		// The account gets this password if the add creates it, so a password that an update generated for an account it failed to create no
		// longer applies to it. An add that then fails without creating the account still forgets the password, so the retry of a failed update
		// that created the account needs --run-as-user-password; administrators don't add applications under the account of a failed update.
		if (!pApplication->m_Settings.m_RunAsUser.f_IsEmpty())
			mp_GeneratedRunAsPasswords.f_Remove(pApplication->m_Settings.m_RunAsUser);
#endif
		_fOnInfo("Unpacking application");

		TCVector<CStr> Files;

		if (pRemoteStorageEnvironment)
		{
			// A package is required for an executable because an application without a package has no directory in guest storage.
			if (!bNullApplication)
			{
				if (CStr Error = fp_CheckEnvironmentStagingStorage(*pRemoteStorageEnvironment); !Error.f_IsEmpty())
					co_return Auditor.f_Exception(Error);

				// The close of encrypted storage waits for the writes below, which resolve their paths by name and would otherwise land on the
				// unencrypted mount point. The cleanup of the unpack directory only deletes, so it runs without the pin.
				++pRemoteStorageEnvironment->m_nHostStagings;
				auto EndHostStaging = g_OnScopeExit / [pRemoteStorageEnvironment]
					{
						pRemoteStorageEnvironment->f_EndHostStaging();
					}
				;

				CStr UnpackRoot = fp_GetEnvironmentStorageDirectory(*pRemoteStorageEnvironment) / ".AppStage" / pApplication->m_Name / "Unpack";
				CStr UnpackDirectory = UnpackRoot / fg_FastRandomID();

				auto CleanupUnpack = g_BlockingActorSubscription / [UnpackRoot]
					{
						try
						{
							if (CFile::fs_FileExists(UnpackRoot))
								CFile::fs_DeleteDirectoryRecursive(UnpackRoot);
						}
						catch (CExceptionFile const &_Exception)
						{
							[[maybe_unused]] auto &Exception = _Exception;
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up the application unpack: {}", Exception);
						}
					}
				;

				{
					auto BlockingActorCheckout = fg_BlockingActor();

					co_await
						(
							g_Dispatch(BlockingActorCheckout)
							/ [=]
							{
								if (CFile::fs_FileExists(UnpackRoot))
									CFile::fs_DeleteDirectoryRecursive(UnpackRoot);
							}
							% "Failed to unpack application"
							% Auditor
						)
					;
				}

				CStr UnpackSource = co_await (fp_PreparePackageSource(SourcePath, UnpackDirectory, pApplication->m_Name, _fOnInfo) % "Failed to unpack application" % Auditor);

				{
					auto BlockingActorCheckout = fg_BlockingActor();

					Files = co_await
						(
							g_Dispatch(BlockingActorCheckout)
							/ [=, Settings = pApplication->m_Settings, pUniqueUserGroup = mp_pUniqueUserGroup, pAbort = mp_pAbortFileReplacements]() mutable
							{
								// Leave ownership unset during host unpacking. The agent resolves the guest users and groups and assigns
								// ownership.
								Settings.m_RunAsUser = {};
								Settings.m_RunAsGroup = {};

								TCVector<CStr> Files;
								fsp_UnpackApplication(UnpackSource, UnpackDirectory, Settings, Files, {}, false, false, true, pUniqueUserGroup, pAbort.f_Get());
								return Files;
							}
							% "Failed to unpack application"
							% Auditor
						)
					;
				}

				EndHostStaging.f_Clear();
				pRemoteStorageEnvironment->f_EndHostStaging();

				TCSharedPointerSupportWeak<CUpdateApplicationState> pStageState = fg_Construct();
				pStageState->m_pApplication = pApplication;
				pStageState->m_pRemoteStorageEnvironment = pRemoteStorageEnvironment;
				pStageState->m_fOnInfo = _fOnInfo;
				pStageState->m_TempraryPath = UnpackDirectory;
				pStageState->m_Files = Files;

				// Staging waits for the guest and defers stops within the guest deferral limit. An apply also waits for the guest and has its
				// own timeout.
				++pPendingInstallEnvironment->m_nPendingInstallGuestWaits;
				auto EndGuestWait = g_OnScopeExit / [pPendingInstallEnvironment]
					{
						--pPendingInstallEnvironment->m_nPendingInstallGuestWaits;
					}
				;

				co_await (fp_StageApplicationInEnvironment(pStageState, pRemoteStorageEnvironment) % "Failed to stage the application in the environment" % Auditor);

				CAppManagerEnvironmentInterface::CApplicationApply Apply;
				Apply.m_Name = pApplication->m_Name;
				Apply.m_StageID = pStageState->m_AgentStageID;
				Apply.m_Files = Files;
				Apply.m_RunAsUser = pApplication->m_Settings.m_RunAsUser;
				Apply.m_RunAsGroup = pApplication->m_Settings.m_RunAsGroup;
				Apply.m_bRunAsUserHasShell = pApplication->m_Settings.m_bRunAsUserHasShell;
				Apply.m_bFailOnExisting = !_bForceInstall;
				// Absent extra info has no JSON representation. The agent accepts an empty string, while invalid nested values still fail
				// encoding.
				if (pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_IsValid())
				{
					auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode the extra info of the version" % Auditor);
					Apply.m_VersionExtraInfo = pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_ToString(nullptr);
				}

				// Recheck the agent before applying because it can disconnect after staging.
				if (!pRemoteStorageEnvironment->m_AgentInterface)
					co_return Auditor.f_Exception(fg_Format("The agent of environment '{}' disconnected before the application files were applied", pRemoteStorageEnvironment->m_Name));

				if (pRemoteStorageEnvironment->f_RefusesFileApplies())
					co_return Auditor.f_Exception(fg_Format("Environment '{}' stopped before the application files were applied", pRemoteStorageEnvironment->m_Name));

				// The distributed app begins stopping before the stop of AppManager closes the guest work, and a shutdown would interrupt the apply
				if (mp_State.m_bStoppingApp || mp_bStoppingApp)
					co_return Auditor.f_Exception("The AppManager is shutting down");

				// Interrupting apply can leave files that require --force-install to replace. Let the apply finish or reach its own timeout,
				// even after the guest deferral expires.
				++pRemoteStorageEnvironment->m_nFileApplies;
				auto EndFileApply = g_OnScopeExit / [pRemoteStorageEnvironment]
					{
						--pRemoteStorageEnvironment->m_nFileApplies;
					}
				;

				co_await
					(
						pRemoteStorageEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ApplyApplicationFiles)
						(fg_Move(Apply))
						.f_Timeout(60.0 * 60.0, "Timed out applying the application files in the environment (1 hour)")
						% "Failed to apply the application files in the environment"
						% Auditor
					)
				;

				pStageState->m_AgentStageCleanup.f_Clear();
				EndFileApply.f_Clear();
				--pRemoteStorageEnvironment->m_nFileApplies;
				EndGuestWait.f_Clear();
				--pPendingInstallEnvironment->m_nPendingInstallGuestWaits;

				co_await CleanupUnpack->f_Destroy();
			}
		}
		else
		{
			// An archive is extracted next to the files it is installed over and then installed like a directory package, so a forced install
			// checks the whole package against the destination before it changes anything there. Its files are moved into place, since the
			// extraction is on the file system of the destination.
			CStr ArchiveUnpackRoot = Directory / "TempVersionUnpack";
			CStr ArchiveUnpackName = fg_FastRandomID();
			CStr ArchiveUnpackDirectory = ArchiveUnpackRoot / ArchiveUnpackName;
			CStr UnpackSource;

			// The name of the application is free again before the cleanup of a failed add runs, so a retry of the add can unpack into the root
			// meanwhile. The cleanup deletes only its own directory, and the root only when it is empty, as for downloads. An extraction that
			// failed before the install gave the owner access to its directories can have left directories without write access, which deleting
			// their entries needs. Shutdown ends the cleanup before its next directory or entry, which leaves the rest of the staging directory
			// under TempVersionUnpack, where backups leave it out and installs allow it to exist. Windows has no CFileBeneath, so there the
			// staging directory is deleted in one call that runs to its end.
			auto CleanupArchiveUnpack = g_BlockingActorSubscription / [ArchiveUnpackRoot, ArchiveUnpackName, ArchiveUnpackDirectory, pAbort = mp_pAbortFileReplacements]
				{
					try
					{
						if (CFile::fs_FileExists(ArchiveUnpackDirectory, EFileAttrib_Directory))
							fsp_GiveOwnerAccessToDirectories(ArchiveUnpackDirectory, pAbort.f_Get());

						if (CFile::fs_FileExists(ArchiveUnpackDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
						{
#ifdef DPlatformFamily_Windows
							CFile::fs_DeleteDirectoryRecursive(ArchiveUnpackDirectory);
#else
							auto fCheckAbort = [&]
								{
									if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
										DMibError("The AppManager is stopping");
								}
							;

							CFileBeneath::fs_DeleteRecursive(ArchiveUnpackRoot, ArchiveUnpackName, fCheckAbort);
#endif
						}

						if (CFile::fs_FileExists(ArchiveUnpackRoot) && CFile::fs_FindFiles(ArchiveUnpackRoot / "*", EFileAttrib_File | EFileAttrib_Directory).f_IsEmpty())
							CFile::fs_DeleteDirectory(ArchiveUnpackRoot);
					}
					catch (CExceptionFile const &_Exception)
					{
						[[maybe_unused]] auto &Exception = _Exception;
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up the application unpack: {}", Exception);
					}
					catch (NException::CException const &_Exception)
					{
						if (!pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							throw;

						[[maybe_unused]] auto &Exception = _Exception;
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Info
								, "The AppManager is stopping, so the application unpack '{}' is left partly deleted: {}"
								, ArchiveUnpackDirectory
								, Exception
							)
						;
					}
				}
			;

			// A failed add unlinks the child before its staging directory is deleted, and the backup that the add restarts then doesn't leave
			// that directory out, so a failed add that restarted the backup of the parent restarts it again only once the staging is deleted.
			auto RestartParentBackupAfterUnpackCleanup = co_await fg_AsyncDestroy
				(
					[this, &CleanupArchiveUnpack, pParentBackupRestarted, ParentName = pApplication->m_Settings.m_ParentApplication]() -> TCFuture<void>
					{
						if (!*pParentBackupRestarted)
							co_return {};

						*pParentBackupRestarted = false;
						auto CleanupUnpack = fg_Move(CleanupArchiveUnpack);
						CStr LocalParentName = ParentName;

						auto CleanupResult = co_await CleanupUnpack->f_Destroy().f_Wrap();
						if (!CleanupResult)
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up the application unpack: {}", CleanupResult.f_GetExceptionStr());

						// The stops of the shutdown end the backup of the parent, so a restart would only start a backup that they then have to end
						if (mp_bStoppingApp || mp_State.m_bStoppingApp)
							co_return {};

						if (auto *pParent = mp_Applications.f_FindEqual(LocalParentName))
							fp_RestartApplicationBackup(*pParent) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart the backup of application '{}'"_f << LocalParentName);

						co_return {};
					}
				)
			;

			if (!bNullApplication)
			{
				// The package was validated above, so an add that fails its validation leaves the backup of the parent running. For an archive the
				// restart is awaited, so the backup that ends doesn't read the extraction. A directory package has no extraction, so its add doesn't
				// wait for the backup to end, and restarts it after the application is added. A parent whose stop has begun keeps its backup
				// until the stop ends it after the pre-stop hook, so the restart leaves it, and an extraction during that hook can be read by
				// its last backup run. That run then only holds extra staging files under TempVersionUnpack of the child, which aren't
				// application data.
				if (auto *pParent = mp_Applications.f_FindEqual(pApplication->m_Settings.m_ParentApplication); pApplication->f_IsChildApp() && pParent && (*pParent)->m_BackupClient)
				{
					CStr Archive;
					{
						auto BlockingActorCheckout = fg_BlockingActor();
						Archive = co_await
							(
								g_Dispatch(BlockingActorCheckout) / [SourcePath]() -> CStr
								{
									return fsp_FindPackageArchive(SourcePath);
								}
								% "Failed to read the application package" % Auditor
							)
						;
					}

					if (auto *pParentNow = mp_Applications.f_FindEqual(pApplication->m_Settings.m_ParentApplication); !Archive.f_IsEmpty() && pParentNow)
					{
						*pParentBackupRestarted = true;
						co_await fp_RestartApplicationBackup(*pParentNow).f_Wrap()
							> fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart the backup of application '{}'"_f << pApplication->m_Settings.m_ParentApplication)
						;
					}

					// A removal of the parent during the waits above closes its encrypted storage, so the extraction would write to the unencrypted mount
					// point. A close in progress at this check, or begun after it, isn't awaited: adding a child and removing its parent are manual commands not run at
					// the same time.
					if (!pApplication->m_pParentApplication || !pApplication->m_pParentApplication->f_EncryptionOpened())
					{
						co_return Auditor.f_Exception
							(
								fg_Format("Parent application '{}' was removed or closed its encrypted storage while the application was added", pApplication->m_Settings.m_ParentApplication)
							)
						;
					}
				}

				UnpackSource = co_await (fp_PreparePackageSource(SourcePath, ArchiveUnpackDirectory, pApplication->m_Name, _fOnInfo) % "Failed to unpack application" % Auditor);
				if (UnpackSource.f_IsEmpty())
					UnpackSource = ArchiveUnpackDirectory;
			}

			auto BlockingActorCheckout = fg_BlockingActor();
			auto [UnpackedFiles, LowPortExecutablesToGrant] = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [=, pUniqueUserGroup = mp_pUniqueUserGroup, pAbort = mp_pAbortFileReplacements]
					() mutable -> TCTuple<TCVector<CStr>, TCMap<CStr, CStr>>
					{
						auto &Settings = pApplication->m_Settings;
						fsp_CreateApplicationUserGroup(Settings, _fOnInfo, Directory / ".home", pUniqueUserGroup);

						TCVector<CStr> Files;

						if (!bNullApplication)
						{
							TCSet<CStr> AllowExist;
							// Environments and VM images whose parent this application is keep their storage here, also after their removal kept it,
							// so a forced install over that storage doesn't list it as package files that the next update deletes.
							AllowExist[Directory / mcp_pEnvironmentStorageDirectory];
							AllowExist[Directory / mcp_pVMImagesDirectory];
							AllowExist[Directory + "/lost+found"];
							AllowExist[Directory + "/.home"];
							AllowExist[Directory + "/.tmp"];
							AllowExist[ArchiveUnpackRoot];
							if (!pDeletePath->f_IsEmpty())
								AllowExist[CFile::fs_GetPath(*pDeletePath)];
							fsp_UnpackApplication
								(
									UnpackSource
									, Directory
									, pApplication->m_Settings
									, Files
									, AllowExist
									, _bForceInstall
									, UnpackSource == ArchiveUnpackDirectory
									, false
									, pUniqueUserGroup
									, pAbort.f_Get()
								)
							;
						}

						auto LowPortExecutablesToGrant = fsp_UpdateApplicationFilePermissions
							(
								Directory
								, pApplication
								, pApplication->m_Settings
								, pApplication->m_LastInstalledVersionInfo
								, pApplication->m_Files
								, pUniqueUserGroup
								, _fOnInfo
								, EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup
								, pAbort.f_Get()
							)
						;

						return {fg_Move(Files), fg_Move(LowPortExecutablesToGrant)};
					}
					% "Failed to unpack application" % Auditor
				)
			;

			Files = fg_Move(UnpackedFiles);
			pApplication->m_LowPortExecutablesToGrant = fg_Move(LowPortExecutablesToGrant);

			RestartParentBackupAfterUnpackCleanup.f_Clear();
			co_await CleanupArchiveUnpack->f_Destroy();
		}

		if (auto *pApplicationsState = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications"))
		{
			if (pApplicationsState->f_GetMember(pApplication->m_Name))
				co_return Auditor.f_Exception(fg_Format("Application with name '{}' already exists", pApplication->m_Name));
		}

		// Recheck whether the application can use the storage because another application can be added while unpacking is suspended.
		if (CStr Sharing = fp_FindApplicationSharingEnvironmentStorage(pApplication->m_Name, pApplication->m_Settings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("Application '{}' would share the environment storage of application '{}'", pApplication->m_Name, Sharing));

		if (CleanupDownload)
		{
			*pAddSucceeded = true;
			co_await CleanupDownload->f_Destroy();
		}

		pApplication->m_Files = fg_Move(Files);

		mp_Applications[pApplication->m_Name] = pApplication;
		Cleanup->f_Clear();

		auto InProgressScope = pApplication->f_SetInProgress("Add Application");

		// The tracked application operation blocks environment removal and counts toward its idle waits.
		if (pPendingInstallEnvironment)
		{
			PendingInstall.f_Clear();
			--pPendingInstallEnvironment->m_nPendingInstalls;
		}

		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		pApplication->m_LastInstalledVersionFinished = pApplication->m_LastInstalledVersion;
		pApplication->m_LastInstalledVersionInfoFinished = pApplication->m_LastInstalledVersionInfo;
		pApplication->m_LastMigratedVersion = pApplication->m_LastInstalledVersion;
		pApplication->m_LastMigratedVersionInfo = pApplication->m_LastInstalledVersionInfo;

		fp_OnApplicationAdded(pApplication);

		// An add that extracted an archive restarted the backup of the parent before the extraction
		if (auto *pParent = mp_Applications.f_FindEqual(pApplication->m_Settings.m_ParentApplication); pApplication->f_IsChildApp() && pParent && !*pParentBackupRestarted)
		{
			fp_RestartApplicationBackup(*pParent)
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart the backup of application '{}'"_f << pApplication->m_Settings.m_ParentApplication)
			;
		}

		// Subscriptions can omit this agent distribution's platform, and a resubscription or a version manager that connects while the package
		// is read or downloaded can send its versions before the application is published. List its platform explicitly after publication so
		// automatic updates see its versions.
		{
			CStr AgentPlatform = pApplication->f_AgentDistributionPlatform();
			CStr const &UpdateSource = pApplication->m_Settings.m_VersionManagerApplication;
			if (!AgentPlatform.f_IsEmpty() && !UpdateSource.f_IsEmpty())
			{
				fp_VersionManagerListPlatformVersions(UpdateSource, AgentPlatform) > [this](TCAsyncResult<void> &&_Result)
					{
						if (!_Result)
							DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to list the versions of an added agent distribution: {}", _Result.f_GetExceptionStr());

						fp_AutoUpdate_Update();
					}
				;
			}
		}

		// A self update source saves that its self-update is pending, which a launch refused during shutdown leaves for the next start.
		pApplication->m_bJustUpdated = true;
		co_await (fp_UpdateApplicationJson(pApplication) % "Failed to save state" % Auditor);

		CAppLaunchResult AppLaunchResult = co_await (fp_LaunchApp(pApplication, false) % "Failed to launch app. Will retry periodically" % Auditor);

		_fOnInfo("Application was successfully added");
		Auditor.f_Info("Application added");
		if (AppLaunchResult.m_StartupError)
			_fOnInfo("Application startup failed: {}"_f << AppLaunchResult.m_StartupError);

		co_await fg_Move(DestroyInProgress);
		co_await fp_SyncNotifications(_Name);

		co_return {};
	}

	// Reads the metadata of a package. A directory containing only one .tar, .tar.gz or .tar.zst file is read as that archive. Fails for a package
	// without a valid VersionInfo.json, so every application installed from a package has a version and a time.
	auto CAppManagerActor::fp_ReadPackageVersionInfo(CStr _Package, TCSet<CStr> _UpdateTags) -> TCFuture<CPackageVersionInfo>
	{
		// Use the file type so metadata lookup agrees with unpacking, including when a directory has an archive suffix.
		bool bArchive = false;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			auto [Package, bPackageIsArchive] = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_Package]()
					{
						if (!CFile::fs_FileExists(_Package, EFileAttrib_Directory))
							return fg_Tuple(_Package, CFile::fs_FileExists(_Package, EFileAttrib_File));

						auto Files = CFile::fs_FindFiles(_Package / "*");
						if (Files.f_GetLen() == 1 && (Files[0].f_EndsWith(".tar.gz") || Files[0].f_EndsWith(".tar.zst") || Files[0].f_EndsWith(".tar")))
							return fg_Tuple(Files[0], CFile::fs_FileExists(Files[0], EFileAttrib_File));

						return fg_Tuple(_Package, false);
					}
				)
			;

			_Package = fg_Move(Package);
			bArchive = bPackageIsArchive;
		}

		CStr VersionInfoContents;
		CTime VersionTime;

		if (bArchive)
		{
			// Use the first match so lookup agrees with version uploads. Only the metadata is read, not the whole archive: a truncated archive
			// fails its extraction, and the operator retries with the complete archive and --force-install, which replaces what the failed
			// extraction left. Shutdown ends the read with its process tree, as a large archive can take long to read.
			CProcessLaunchActor::CSimpleLaunch Launch
				{
					mp_State.m_RootDirectory / "bin/bsdtar"
					,
					{
						"-xqOf"
						, _Package
						, "*VersionInfo.json"
					}
					, CFile::fs_GetPath(_Package)
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				}
			;

			auto LaunchResult = co_await (fp_LaunchSimpleEndedAtShutdown(fg_Move(Launch)) % "Failed to extract VersionInfo.json from the package");

			// CloudClient uploads an archive with the time of the archive file, in milliseconds as the version manager records it. A copy that
			// discards that time gets the copy's time unless the version manager offers the version. Update selection compares that time only
			// for the same ID and across branches.
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				VersionTime = co_await
					(
						(
							g_Dispatch(BlockingActorCheckout) / [_Package]
							{
								return CTimeConvert::fs_FromUnixMilliseconds(CTimeConvert(CFile::fs_GetWriteTime(_Package)).f_UnixMilliseconds());
							}
						)
						% "Failed to read the time of the package"
					)
				;
			}

			// Accept the UTF-8 byte order mark emitted by fs_WriteStringToFile.
			VersionInfoContents = LaunchResult.f_GetStdOut();
			if (VersionInfoContents.f_StartsWith("\xEF\xBB\xBF"))
				VersionInfoContents = VersionInfoContents.f_Extract(3);
		}
		else
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			auto [Contents, Time] = co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [_Package]
						{
							if (!CFile::fs_FileExists(_Package, EFileAttrib_Directory))
								DMibError("The package '{}' is neither a directory nor an archive"_f << _Package);

							CStr VersionInfoFile;

							if (CFile::fs_FileExists(_Package / "VersionInfo.json", EFileAttrib_File))
								VersionInfoFile = _Package / "VersionInfo.json";
							else
							{
								auto Files = CFile::fs_FindFiles(_Package / "*VersionInfo.json", EFileAttrib_File, false);

								if (Files.f_IsEmpty())
									DMibError("The package '{}' has no VersionInfo.json"_f << _Package);
								if (Files.f_GetLen() != 1)
									DMibError("The package '{}' has more than one *VersionInfo.json"_f << _Package);

								VersionInfoFile = Files[0];
							}

							// Use the newest file time in milliseconds so directory packages agree with the time recorded on upload.
							CFile::CFindFilesOptions FindOptions{_Package + "/*", true};
							FindOptions.m_AttribMask = EFileAttrib_File;
							CTime Newest;
							for (auto &FoundFile : CFile::fs_FindFiles(FindOptions))
							{
								// Use the link's timestamp if reading its target's timestamp fails, including for a dangling link.
								CTime FoundTime;
								if (FoundFile.m_Attribs & EFileAttrib_Link)
								{
									try
									{
										FoundTime = CFile::fs_GetWriteTime(FoundFile.m_Path);
									}
									catch (CExceptionFile const &)
									{
										FoundTime = CFile::fs_GetWriteTimeOnLink(FoundFile.m_Path);
									}
								}
								else
									FoundTime = CFile::fs_GetWriteTime(FoundFile.m_Path);

								if (!Newest.f_IsValid() || FoundTime > Newest)
									Newest = FoundTime;
							}

							CTime VersionTime = CTimeConvert::fs_FromUnixMilliseconds(CTimeConvert(Newest).f_UnixMilliseconds());
							return fg_Tuple(CFile::fs_ReadStringFromFile(VersionInfoFile, true), VersionTime);
						}
					)
					% "Failed to read version info from package"
				)
			;

			VersionInfoContents = fg_Move(Contents);
			VersionTime = Time;
		}

		CPackageVersionInfo PackageInfo;

		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Invalid VersionInfo.json in the package");

			CEJsonSorted VersionInfoJson = CEJsonSorted::fs_FromString(VersionInfoContents);

			CStr Application;
			CStr Version;
			CStr Configuration;
			CStr Platform;
			CEJsonSorted ExtraInfo;

			if (auto *pValue = VersionInfoJson.f_GetMember("Application", EJsonType_String))
				Application = pValue->f_String();
			if (auto *pValue = VersionInfoJson.f_GetMember("Version", EJsonType_String))
				Version = pValue->f_String();
			if (auto *pValue = VersionInfoJson.f_GetMember("Configuration", EJsonType_String))
				Configuration = pValue->f_String();
			if (auto *pValue = VersionInfoJson.f_GetMember("Platform", EJsonType_String))
				Platform = pValue->f_String();
			if (auto *pValue = VersionInfoJson.f_GetMember("ExtraInfo", EJsonType_Object))
				ExtraInfo = pValue->f_Object();

			if (Application.f_IsEmpty())
				DMibError("Application must be specified");
			if (Version.f_IsEmpty())
				DMibError("Version must be specified");

			if (!CVersionManager::fs_IsValidApplicationName(Application))
				DMibError("Application format is invalid");

			{
				CStr Error;
				if (!CVersionManager::fs_IsValidVersionIdentifier(Version, Error, &PackageInfo.m_VersionID.m_VersionID))
					DMibError(fg_Format("Version identifier format is invalid: {}", Error));
			}

			if (!CVersionManager::fs_IsValidPlatform(Platform))
				DMibError("Invalid version platform format");

			PackageInfo.m_VersionID.m_Platform = Platform;
			PackageInfo.m_VersionInfo.m_Configuration = Configuration;
			PackageInfo.m_VersionInfo.m_ExtraInfo = fg_Move(ExtraInfo);
			PackageInfo.m_VersionInfo.m_Time = VersionTime;
			PackageInfo.m_Application = fg_Move(Application);
		}

		// Prefer the version manager's time to the local package timestamp when the application, version ID and platform match a cached entry.
		// AppManager uses that time for local update selection. A build replaced under the same version ID is identified by
		// that ID, so a package of the replaced build gets the replacement's time. The tags and retry sequence of the offer make a failure of the
		// package count for the update tags of the application and hold the offered build. Without an offer, the failure is reported only by the
		// update that ran it. The caller has a package of the build, so its offered metadata needs no access to the version manager application.
		// Version managers can offer the build with different tags and retry sequences. Automatic selection takes the newest offer with
		// _UpdateTags, so the package takes that offer's metadata, which a failure of the package then holds.
		// The offers of the version ID are found through the index by version ID, and the newest offer with _UpdateTags is taken, or the newest
		// offer when none has them.
		if (auto *pVersionManagerApplication = mp_VersionManagerApplications.f_FindEqual(PackageInfo.m_Application))
		{
			CVersionManagerVersion::CCompareApplicationByTime CompareByTime;
			CVersionManagerVersion const *pOffered = nullptr;
			bool bOfferedHasTags = false;

			// The search stops at the first offer it finds with the version ID, which can be any of them, so an offer with the version ID counts as
			// greater than it, and the search finds the first one.
			auto fCompareLowerBound = []<typename tf_CRight>(CVersionManagerVersion const &_Version, tf_CRight const &_Right) -> COrdering_Partial
				{
					if constexpr (NTraits::cIsSame<tf_CRight, CVersionManagerVersion>)
						return CVersionManagerVersion::CCompareApplication()(_Version, _Right);
					else
					{
						COrdering_Partial Result = _Version.f_GetVersionID() <=> _Right;
						if (Result == 0)
							return COrdering_Partial::greater;

						return Result;
					}
				}
			;

			decltype(pVersionManagerApplication->m_Versions)::CIteratorConst iVersion;
			iVersion.f_InitForSearch(pVersionManagerApplication->m_Versions);
			for (iVersion.f_FindSmallestGreaterThanEqualForward(PackageInfo.m_VersionID, fCompareLowerBound); iVersion && iVersion->f_GetVersionID() == PackageInfo.m_VersionID; ++iVersion)
			{
				auto &RemoteVersion = *iVersion;

				bool bHasTags = true;
				for (auto &Tag : _UpdateTags)
				{
					if (!RemoteVersion.m_VersionInfo.m_Tags.f_FindEqual(Tag))
					{
						bHasTags = false;
						break;
					}
				}

				if (!pOffered || (bHasTags && !bOfferedHasTags) || (bHasTags == bOfferedHasTags && CompareByTime(RemoteVersion, *pOffered) > 0))
				{
					pOffered = &RemoteVersion;
					bOfferedHasTags = bHasTags;
				}
			}

			if (pOffered)
			{
				PackageInfo.m_VersionInfo.m_Time = pOffered->m_VersionInfo.m_Time;
				PackageInfo.m_VersionInfo.m_Tags = pOffered->m_VersionInfo.m_Tags;
				PackageInfo.m_VersionInfo.m_RetrySequence = pOffered->m_VersionInfo.m_RetrySequence;
				PackageInfo.m_VersionInfo.m_nFiles = pOffered->m_VersionInfo.m_nFiles;
				PackageInfo.m_VersionInfo.m_nBytes = pOffered->m_VersionInfo.m_nBytes;
			}
		}

		co_return fg_Move(PackageInfo);
	}
}
