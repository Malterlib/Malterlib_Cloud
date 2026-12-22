// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnableSelfUpdate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		bool bFromFile = _Params["FromFile"].f_Boolean();
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		// Authorize the named application before reading a host path supplied by the caller. Check access to any additional agent
		// application the metadata identifies before installing it.
		{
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
					if (iEquals >= 0 && Entry.f_Left(iEquals) != DMalterlibCloudPlatform) // The platform of this host is skipped below
						fAddApplicationPermission("SelfUpdate.{}"_f << Entry.f_Left(iEquals));
				}
			}

			NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
				(
					mp_Permissions.f_HasPermissions("Enable self update in AppManager", Permissions, CallingHostInfo) % "Permission denied enabling self update" % Auditor
				)
			;

			for (auto &Queries : Permissions)
			{
				auto &Key = Permissions.fs_GetKey(Queries);
				if (!HasPermissions[Key])
					co_return Auditor.f_AccessDenied(CStr("(Enable self update, {})"_f << Key), Queries);
			}
		}

		// Read the main --from-file package to identify its platform even if the host source is already installed. An explicit
		// <Platform>=<Path> supplies a local agent package independently of --from-file.
		CStr DetectedPlatform;
		if (bFromFile)
		{
			CStr Package = _Params["Package"].f_AsString();
			if (!Package.f_IsEmpty())
			{
				CStr FromLocalFile = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(Package, mp_State.m_RootDirectory));

				auto PackageInfo = co_await (fp_ReadPackageVersionInfo(FromLocalFile) % "Failed to read version info from package" % Auditor);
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

				// Skip explicit entries for the host platform. The host-platform alias can fall back to the host's self-update source.
				if (AgentPlatform.m_Platform == DMalterlibCloudPlatform)
					continue;

				if (AgentPlatform.m_LocalPath.f_IsEmpty() && bFromFile)
				{
					co_return Auditor.f_Exception
						(
							"With --from-file, agent platform '{}' needs a local package. "
							"Specify it as <Platform>=<Path>, for example {}=/opt/Deploy/AppManager_Linux_arm64."_f
							<< AgentPlatform.m_Platform
							<< AgentPlatform.m_Platform
						)
					;
				}

				AgentPlatforms.f_Insert(fg_Move(AgentPlatform));
			}
		}

		for (auto &AgentPlatform : AgentPlatforms)
		{
			if (AgentPlatform.m_LocalPath.f_IsEmpty())
				continue;

			auto PackageInfo = co_await
				(
					fp_ReadPackageVersionInfo(CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(AgentPlatform.m_LocalPath, mp_State.m_RootDirectory)))
					% CStr("Failed to read the version info of the package '{}' for agent platform '{}'"_f << AgentPlatform.m_LocalPath << AgentPlatform.m_Platform)
					% Auditor
				)
			;

			if (PackageInfo.m_VersionID.m_Platform != AgentPlatform.m_Platform)
			{
				co_return Auditor.f_Exception
					(
						"Package '{}' for agent platform '{}' declares platform '{}'"_f << AgentPlatform.m_LocalPath << AgentPlatform.m_Platform << PackageInfo.m_VersionID.m_Platform
					)
				;
			}
		}

		CStr MainName = bPackageIsAgent ? CStr("SelfUpdate.{}"_f << DetectedPlatform) : _Params["Name"].f_String();

		// Keep existing entries with the expected role and platform so a multi-platform request can be repeated after interruption. Check
		// the in-memory application list, which can include an add still saving its state or a removal still waiting.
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
					o_Error = "Application '{}' already exists and is not the self-update source"_f << _Name;
					return true;
				}

				*_pCommandLine += "Application '{}' is already installed\n"_f << _Name;
				return true;
			}
		;

		if (!AgentPlatforms.f_IsEmpty() || bPackageIsAgent)
		{
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
			// Check access for all requested names before the adds suspend, since another request can create an application in between.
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

				for (auto &Queries : Permissions)
				{
					auto &Key = Permissions.fs_GetKey(Queries);
					if (!HasPermissions[Key])
						co_return Auditor.f_AccessDenied(CStr("(Enable self update, App/{})"_f << Key), Queries);
				}
			}
		}

		// Remove update scripts for agent distributions because a script run from their host application would execute on the host.
		auto fRemoveUpdateScripts = [](CEJsonSorted &o_Params)
			{
				for (auto *pScript : {"UpdateScript_PreUpdate", "UpdateScript_PostUpdate", "UpdateScript_PostLaunch", "UpdateScript_OnError"})
				{
					if (o_Params.f_GetMember(pScript))
						o_Params.f_RemoveMember(pScript);
				}
			}
		;

		// Install agent distributions first because installing the host source can restart AppManager. Replace retained files from an
		// earlier interrupted add.
		for (auto &AgentPlatform : AgentPlatforms)
		{
			CStr InstalledError;
			if (fIsInstalled(CStr("SelfUpdate.{}"_f << AgentPlatform.m_Platform), AgentPlatform.m_Platform, InstalledError))
			{
				if (!InstalledError.f_IsEmpty())
					co_return Auditor.f_Exception(InstalledError);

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
					co_return Auditor.f_Exception(InstalledError);

				co_return 0;
			}
		}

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

		CAddApplicationParams Params;
		Params.m_Name = Name;
		Params.m_Settings = Settings;
		Params.m_ChangedSettings = ChangedSettings;
		Params.m_FromLocalFile = bFromFile ? Package : CStr();
		Params.m_Version = VersionID;
		Params.m_CallingHostInfo = CallingHostInfo;
		Params.m_bForceOverwriteEncryption = bForceOverwrite;
		Params.m_bForceInstall = bForceInstall;
		Params.m_bSettingsFromVersionInfo = bSettingsFromVersionInfo;
		Params.m_fOnInfo = [_pCommandLine](CStr const &_Info)
			{
				*_pCommandLine += _Info + DMibNewLine;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Add: {}", _Info);
			}
		;

		auto Result = co_await fp_AddApplication(fg_Move(Params)).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}
}
