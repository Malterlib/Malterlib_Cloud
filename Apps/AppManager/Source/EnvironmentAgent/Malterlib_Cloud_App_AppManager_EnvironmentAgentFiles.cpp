// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CEnvironmentAgentRole::fsp_SetOwnersUpTo(CStr const &_Directory, CStr const &_Path, CStr const &_User, CStr const &_Group)
	{
		CStr Path = _Path;
		while (Path.f_GetLen() >= _Directory.f_GetLen())
		{
			if (!_User.f_IsEmpty())
				CFile::fs_SetOwner(Path, _User);
			if (!_Group.f_IsEmpty())
				CFile::fs_SetGroup(Path, _Group);
			Path = CFile::fs_GetPath(Path);
		}
	}

	void CAppManagerActor::CEnvironmentAgentRole::fsp_ReassignApplicationFileOwnership(CStr const &_Directory, CStr const &_User, CStr const &_Group)
	{
		CStr OldUser = CFile::fs_GetOwner(_Directory);
		CStr OldGroup = CFile::fs_GetGroup(_Directory);

		bool bChangeUser = !_User.f_IsEmpty() && _User != OldUser;
		bool bChangeGroup = !_Group.f_IsEmpty() && _Group != OldGroup;

		if (!bChangeUser && !bChangeGroup)
			return;

		auto Paths = CFile::fs_FindFiles(_Directory / "*", EFileAttrib_Directory | EFileAttrib_File, true, false);
		Paths.f_Insert(_Directory);
		for (auto &Path : Paths)
		{
			if (CFile::fs_GetAttributesOnLink(Path) & EFileAttrib_Link)
				continue;

			if (bChangeUser && CFile::fs_GetOwner(Path) == OldUser)
				CFile::fs_SetOwner(Path, _User);
			if (bChangeGroup && CFile::fs_GetGroup(Path) == OldGroup)
				CFile::fs_SetGroup(Path, _Group);
		}
	}

	// Use this pass for guest-managed storage. An ownership change here also affects other hard links to the same file.
	void CAppManagerActor::CEnvironmentAgentRole::fsp_SetDirectoryOwnerSkippingLinks(CStr const &_Directory, CStr const &_User, CStr const &_Group)
	{
		auto Paths = CFile::fs_FindFiles(_Directory / "*", EFileAttrib_Directory | EFileAttrib_File, true, false);
		Paths.f_Insert(_Directory);
		for (auto &Path : Paths)
		{
			if (CFile::fs_GetAttributesOnLink(Path) & EFileAttrib_Link)
				continue;

			if (!_User.f_IsEmpty())
				CFile::fs_SetOwner(Path, _User);
			if (!_Group.f_IsEmpty())
				CFile::fs_SetGroup(Path, _Group);
		}
	}

	void CAppManagerActor::CEnvironmentAgentRole::fsp_CheckNoExistingFiles(CStr const &_Directory)
	{
		TCSet<CStr> AllowExist;
		AllowExist[_Directory + "/lost+found"];
		AllowExist[_Directory + "/.home"];
		AllowExist[_Directory + "/.tmp"];
		AllowExist[_Directory / "TempVersion"];

		auto FoundFiles = CFile::fs_FindFiles(_Directory + "/*");
		for (auto &File : FoundFiles)
		{
			if (!AllowExist.f_FindEqual(File))
			{
				DMibError
					(
						"Files of an earlier application with this name exist at: '{}'. Add with --force-install to reuse them, or to delete them add with "
						"--force-install and remove with --delete-application-data"_f
						<< _Directory
					)
				;
			}
		}
	}

	void CAppManagerActor::CEnvironmentAgentRole::fsp_ReplaceWithStagedFiles
		(
			CAppManagerEnvironmentInterface::CApplicationApply const &_Apply
			, CStr const &_Directory
			, CStr const &_User
			, CStr const &_Group
		)
	{
		CStr StageDirectory = _Directory / "TempVersion" / _Apply.m_StageID;

		TCSet<CStr> NewDirectories;
		for (auto &File : _Apply.m_Files)
		{
			CStr SourcePath = StageDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				NewDirectories[File];
		}

		auto fIsRealDirectory = [&](CStr const &_File)
			{
				CStr DestinationPath = _Directory / _File;
				return CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory)
					&& !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link)
					&& !fg_AppManager_HasLinkedParent(_Directory, _File)
				;
			}
		;

		for (auto &File : _Apply.m_OldFiles)
		{
			if (fg_AppManager_IsInPrivateDirectory(File))
				continue;

			if (NewDirectories.f_FindEqual(File) && fIsRealDirectory(File))
				continue;

			fg_AppManager_DeleteApplicationFile(_Directory, File);
		}

		// Keep existing directory modes. Apply normalized package modes to directories created during replacement.
		TCSet<CStr> KeptDirectories;
		for (auto &File : _Apply.m_Files)
		{
			if (fIsRealDirectory(File))
				KeptDirectories[File];
		}

		if (CFile::fs_FileExists(_Directory, EFileAttrib_Directory))
			fsp_ReassignApplicationFileOwnership(_Directory, _User, _Group);

		TCVector<CStr> MovedFiles;
		for (auto &File : _Apply.m_Files)
		{
			CStr SourcePath = fg_Format("{}/{}", StageDirectory, File);
			CStr DestinationPath = fg_Format("{}/{}", _Directory, File);
			if (CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link))
			{
				// When the old file list is empty, skip overwriting existing files or links under .home or .tmp.
				if (_Apply.m_OldFiles.f_IsEmpty() && fg_AppManager_IsInPrivateDirectory(File) && CFile::fs_FileExists(DestinationPath, EFileAttrib_File | EFileAttrib_Link))
					continue;

				fg_AppManager_CreateApplicationDirectory(_Directory, CFile::fs_GetPath(File));
				CFile::fs_AtomicReplaceFile(SourcePath, DestinationPath);
				MovedFiles.f_Insert(DestinationPath);
			}
			else if (CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
			{
				fg_AppManager_CreateApplicationDirectory(_Directory, File);
				if (!KeptDirectories.f_FindEqual(File))
				{
					CFile::fs_SetAttributes(DestinationPath, (CFile::fs_GetAttributes(SourcePath) & ~EFileAttrib_Directory) | EFileAttrib_UnixAttributesValid);
					fsp_UpdateAttributes(DestinationPath);
				}
				fsp_SetOwnersUpTo(_Directory, DestinationPath, _User, _Group);
			}
		}

		for (auto &DestinationPath : MovedFiles)
		{
			// Skip ownership and mode changes on links. A link can point outside the application or to a target that launch dependencies
			// have yet to install.
			if (!(CFile::fs_GetAttributesOnLink(DestinationPath) & EFileAttrib_Link))
			{
				if (!_User.f_IsEmpty())
					CFile::fs_SetOwner(DestinationPath, _User);
				if (!_Group.f_IsEmpty())
					CFile::fs_SetGroup(DestinationPath, _Group);

				fsp_UpdateAttributes(DestinationPath);
			}

			fsp_SetOwnersUpTo(_Directory, CFile::fs_GetPath(DestinationPath), _User, _Group);
		}
	}

#ifdef DPlatformFamily_Linux
	// Grant capabilities on a blocking actor. A missing tool or unsupported filesystem can leave the application running without the grant.
	// Check the executable and its parent components below the application directory, including for Local agents.
	void CAppManagerActor::CEnvironmentAgentRole::fsp_SetLowPortExecutableCapabilities(CStr const &_Directory, TCVector<CStr> const &_LowPortExecutables)
	{
		for (auto &Executable : _LowPortExecutables)
		{
			try
			{
				CStr ExecutablePath = fg_AppManager_LowPortExecutablePath(_Directory, Executable);
				if (ExecutablePath.f_IsEmpty())
					continue;

				CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "Failed to set up low port executable support running 'setcap cap_net_bind_service=ep {}': {}"
						, _Directory / Executable
						, _Exception
					)
				;
			}
		}
	}

	TCVector<CStr> CAppManagerActor::CEnvironmentAgentRole::fsp_LowPortExecutables(CStr const &_VersionExtraInfo)
	{
		if (_VersionExtraInfo.f_IsEmpty())
			return {};

		TCVector<CStr> Executables;
		try
		{
			CEJsonSorted ExtraInfo = CEJsonSorted::fs_FromString(_VersionExtraInfo);
			if (auto *pLowPortExecutables = ExtraInfo.f_GetMember("LowPortExecutables", EJsonType_Array))
			{
				for (auto &Executable : pLowPortExecutables->f_Array())
				{
					if (Executable.f_IsString())
						Executables.f_Insert(Executable.f_String());
				}
			}
		}
		catch (CException const &_Exception)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the low port executables of the version: {}", _Exception);
		}

		return Executables;
	}
#endif

	void CAppManagerActor::CEnvironmentAgentRole::fsp_CheckStagedApplicationFiles(CStr const &_StageID, bool _bFailOnExisting, CStr const &_Directory)
	{
		if (!CFile::fs_FileExists(_Directory / "TempVersion" / _StageID, EFileAttrib_Directory))
			DMibError(fg_Format("The application stage '{}' does not exist", _StageID));

		if (_bFailOnExisting && CFile::fs_FileExists(_Directory, EFileAttrib_Directory))
			fsp_CheckNoExistingFiles(_Directory);
	}

	void CAppManagerActor::CEnvironmentAgentRole::fsp_ApplyStagedApplicationFiles
		(
			CAppManagerEnvironmentInterface::CApplicationApply const &_Apply
			, CStr const &_Directory
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
		)
	{
		CStr StageRoot = _Directory / "TempVersion";

		fsp_CheckStagedApplicationFiles(_Apply.m_StageID, _Apply.m_bFailOnExisting, _Directory);

		// Check staged directory paths before moving files. The staged application account can change entries before the apply begins.
		for (auto &File : _Apply.m_Files)
		{
			if (fg_AppManager_HasLinkedParent(_Directory, "TempVersion/{}/{}"_f << _Apply.m_StageID << File))
				DMibError(fg_Format("The staged application file '{}' is below a link", File));
		}

		CApplicationSettings Settings;
		Settings.m_RunAsUser = _Apply.m_RunAsUser;
		Settings.m_RunAsGroup = _Apply.m_RunAsGroup;
		Settings.m_bRunAsUserHasShell = _Apply.m_bRunAsUserHasShell;

		fsp_CreateApplicationAccounts
			(
				Settings
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment agent apply: {}", _Info);
				}
				, _Directory
				, _pUniqueUserGroup
			)
		;

		CStr User = _pUniqueUserGroup->f_GetUser(Settings.m_RunAsUser);
		CStr Group = _pUniqueUserGroup->f_GetGroup(Settings.m_RunAsGroup);

		fsp_ReplaceWithStagedFiles(_Apply, _Directory, User, Group);

#ifdef DPlatformFamily_Linux
		fsp_SetLowPortExecutableCapabilities(_Directory, fsp_LowPortExecutables(_Apply.m_VersionExtraInfo));
#endif

		// Keep private directories within the application's own storage when preparing a replacement.
		fg_AppManager_CreateApplicationDirectory(_Directory, ".home");
		fg_AppManager_CreateApplicationDirectory(_Directory, ".tmp");
		fsp_SetOwnersUpTo(_Directory, _Directory + "/.home", User, Group);
		fsp_SetOwnersUpTo(_Directory, _Directory + "/.tmp", User, Group);

		fsp_SetApplicationDirectoryAttributes(_Directory);

		CFile::fs_DeleteDirectoryRecursive(StageRoot);
	}
}
