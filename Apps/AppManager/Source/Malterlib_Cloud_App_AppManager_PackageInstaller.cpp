// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
#ifndef DPlatformFamily_Windows
	static constexpr EFileAttrib gc_PackagePermissions
		= EFileAttrib_UserRead
		| EFileAttrib_UserWrite
		| EFileAttrib_UserExecute
		| EFileAttrib_GroupRead
		| EFileAttrib_GroupWrite
		| EFileAttrib_GroupExecute
		| EFileAttrib_EveryoneRead
		| EFileAttrib_EveryoneWrite
		| EFileAttrib_EveryoneExecute
	;
	static constexpr EFileAttrib gc_OwnerAccess = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;
#endif

	void CAppManagerActor::fsp_GiveOwnerAccessToDirectories(CStr const &_Directory, NAtomic::TCAtomic<bool> const *_pAbort)
	{
#ifndef DPlatformFamily_Windows
		auto fCheckAbort = [_pAbort]
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The unpacking of the application was aborted");
			}
		;

		CFile::CFindFilesOptions DirectoryOptions(_Directory + "/*", true);
		DirectoryOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_Link;
		DirectoryOptions.m_fCheckAbort = fCheckAbort;

		for (auto &Found : CFile::fs_FindFiles(DirectoryOptions))
		{
			fCheckAbort();

			if (!(Found.m_Attribs & EFileAttrib_Directory) || (Found.m_Attribs & EFileAttrib_Link))
				continue;

			auto Attributes = CFile::fs_GetAttributes(Found.m_Path);
			if ((Attributes & gc_OwnerAccess) != gc_OwnerAccess)
				CFile::fs_SetAttributes(Found.m_Path, EFileAttrib_UnixAttributesValid | gc_OwnerAccess | (Attributes & gc_PackagePermissions));
		}
#endif
	}

	CAppManagerActor::CPackageInstaller::CPackageInstaller(COptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	// Return installed paths relative to the destination and exclude allowed paths. An empty source means the destination already contains
	// the extracted files. This call blocks on the filesystem and checks cancellation before the next entry.
	TCVector<CStr> CAppManagerActor::CPackageInstaller::f_Install()
	{
		if (!mp_Options.m_Source.f_IsEmpty() && !CFile::fs_FileExists(mp_Options.m_Source, EFileAttrib_Directory))
			DMibError("Extract package '{}' before installing it"_f << mp_Options.m_Source);

#ifndef DPlatformFamily_Windows
		// Moving files and cleaning up a rejected extraction need write access to each extracted parent.
		if (mp_Options.m_bMoveSourceFiles && !mp_Options.m_Source.f_IsEmpty())
			fsp_GiveOwnerAccessToDirectories(mp_Options.m_Source, mp_Options.m_pAbort.f_Get());
#endif

		if (!mp_Options.m_bForceInstall && !mp_Options.m_Source.f_IsEmpty() && CFile::fs_FileExists(mp_Options.m_Destination))
		{
			auto FoundFiles = CFile::fs_FindFiles(mp_Options.m_Destination + "/*");
			for (auto &File : FoundFiles)
			{
				if (!mp_Options.m_AllowExist.f_FindEqual(File))
					DMibError(fg_Format("Application already exists at: '{}'. You have to manually delete it to reuse the name", mp_Options.m_Destination));
			}
		}

		bool bIntoExisting = !mp_Options.m_Source.f_IsEmpty() && CFile::fs_FileExists(mp_Options.m_Destination, EFileAttrib_Directory);

		if (mp_Options.m_bMoveSourceFiles && bIntoExisting)
			fp_RemoveKeptEntriesFromSource();

		if (mp_Options.m_bForceInstall && bIntoExisting)
		{
			fp_CheckReplacements();
#ifndef DPlatformFamily_Windows
			fp_SetKeptDirectoryModes();
#endif
			if (mp_Options.m_bMoveSourceFiles)
				fp_MoveReplacedFiles();
		}

		if (!mp_Options.m_Source.f_IsEmpty())
			fp_CopyPackage();

		if (!mp_Options.m_Settings.m_Executable.f_IsEmpty())
			fp_CheckExecutable();

		return fp_FinishFiles();
	}

	void CAppManagerActor::CPackageInstaller::fp_CheckAbort() const
	{
		if (mp_Options.m_pAbort && mp_Options.m_pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
			DMibError("The unpacking of the application was aborted");
	}

	TCVector<CFile::CFoundFile> CAppManagerActor::CPackageInstaller::fp_SourceEntries() const
	{
		CFile::CFindFilesOptions SourceOptions(mp_Options.m_Source + "/*", true);
		SourceOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
		SourceOptions.m_fCheckAbort = [this]
			{
				fp_CheckAbort();
			}
		;

		return CFile::fs_FindFiles(SourceOptions);
	}

	CStr CAppManagerActor::CPackageInstaller::fp_DestinationPath(CFile::CFoundFile const &_Found) const
	{
		return mp_Options.m_Destination / _Found.m_Path.f_Extract(mp_Options.m_Source.f_GetLen() + 1);
	}

	// Match whole path components so a name such as .Environment.toml remains a package file.
	bool CAppManagerActor::CPackageInstaller::fp_IsAllowedToExist(CStr const &_Path) const
	{
		CStr Path = fg_AppManager_FoldFileName(_Path);
		for (auto &AllowPath : mp_Options.m_AllowExist)
		{
			CStr Allow = fg_AppManager_FoldFileName(AllowPath);
			if (Path == Allow || Path.f_StartsWith(Allow + "/"))
				return true;
		}

		// Child applications can have such directories too, also after they were removed
		CStr Prefix = mp_Options.m_Destination + "/";
		return _Path.f_StartsWith(Prefix) && fsp_IsInEnvironmentStorage(_Path.f_Extract(Prefix.f_GetLen()), false);
	}

	CStr CAppManagerActor::CPackageInstaller::fp_DirectoryReplacementError(CStr const &_Path) const
	{
		if (!CFile::fs_FileExists(_Path, EFileAttrib_Directory) || CFile::fs_FileExists(_Path, EFileAttrib_Link))
			return {};

		CFile::CFindFilesOptions Options(_Path + "/*", false);
		Options.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
		Options.m_fCheckAbort = [this]
			{
				fp_CheckAbort();
			}
		;

		if (CFile::fs_FindFiles(Options).f_IsEmpty())
			return {};

		return "The package has a file or link at '{}', where a directory with files exists. Move the directory away to install the package."_f << _Path;
	}

	// Skip preflight checks below a destination link that the copy replaces with a directory.
	bool CAppManagerActor::CPackageInstaller::fp_IsBelowLink(CStr const &_DestinationPath) const
	{
		for (CStr Parent = CFile::fs_GetPath(_DestinationPath); Parent.f_GetLen() > mp_Options.m_Destination.f_GetLen(); Parent = CFile::fs_GetPath(Parent))
		{
			if (CFile::fs_FileExists(Parent, EFileAttrib_Link))
				return true;
		}

		return false;
	}

	// Deleting an entry on POSIX requires write access to its parent. Changing the entry's mode could affect a link target. Windows handles
	// read-only entries by setting attributes on the link itself when needed.
	void CAppManagerActor::CPackageInstaller::fp_DeleteEntry(CFile::CFoundFile const &_Entry)
	{
		if ((_Entry.m_Attribs & EFileAttrib_Directory) && !(_Entry.m_Attribs & EFileAttrib_Link))
		{
			CFile::fs_DeleteDirectory(_Entry.m_Path);
			return;
		}

#ifdef DPlatformFamily_Windows
		if (_Entry.m_Attribs & EFileAttrib_ReadOnly)
			CFile::fs_MakeFileWritable(_Entry.m_Path);
#endif
		CFile::fs_DeleteFile(_Entry.m_Path);
	}

	void CAppManagerActor::CPackageInstaller::fp_DeleteTree(CFile::CFoundFile const &_Root)
	{
		CFile::CFindFilesOptions Options(_Root.m_Path + "/*", true);
		Options.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link | EFileAttrib_FindDirectoryLast;
		Options.m_fCheckAbort = [this]
			{
				fp_CheckAbort();
			}
		;

		for (auto &Entry : CFile::fs_FindFiles(Options))
		{
			fp_CheckAbort();
			fp_DeleteEntry(Entry);
		}

		fp_DeleteEntry(_Root);
	}

	// Under paths allowed to exist, prune staged entries where a destination file or link already exists, or where the types conflict.
	// Keep missing children when both entries are directories. The copy must never descend through a retained file or link.
	void CAppManagerActor::CPackageInstaller::fp_RemoveKeptEntriesFromSource()
	{
		for (auto &Found : fp_SourceEntries())
		{
			fp_CheckAbort();

			if (!CFile::fs_FileExists(Found.m_Path) && !CFile::fs_FileExists(Found.m_Path, EFileAttrib_Link))
				continue;

			CStr DestinationPath = fp_DestinationPath(Found);
			if (!fp_IsAllowedToExist(DestinationPath))
				continue;

			bool bDestinationLink = CFile::fs_FileExists(DestinationPath, EFileAttrib_Link);
			if (!bDestinationLink && !CFile::fs_FileExists(DestinationPath))
				continue;

			bool bSourceDirectory = (Found.m_Attribs & EFileAttrib_Directory) && !(Found.m_Attribs & EFileAttrib_Link);
			if (bSourceDirectory && !bDestinationLink && CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory))
				continue;

			if (bSourceDirectory)
				fp_DeleteTree(Found);
			else
				fp_DeleteEntry(Found);
		}
	}

	// Check the whole source before modifying the destination so refusal to replace a nonempty directory leaves it intact.
	void CAppManagerActor::CPackageInstaller::fp_CheckReplacements()
	{
		for (auto &Found : fp_SourceEntries())
		{
			fp_CheckAbort();

			if ((Found.m_Attribs & EFileAttrib_Directory) && !(Found.m_Attribs & EFileAttrib_Link))
				continue;

			CStr DestinationPath = fp_DestinationPath(Found);
			if (fp_IsAllowedToExist(DestinationPath))
				continue;

			if (fp_IsBelowLink(DestinationPath))
				continue;

			if (CStr Error = fp_DirectoryReplacementError(DestinationPath); !Error.f_IsEmpty())
				DMibError(Error);
		}
	}

#ifndef DPlatformFamily_Windows
	void CAppManagerActor::CPackageInstaller::fp_SetKeptDirectoryModes()
	{
		for (auto &Found : fp_SourceEntries())
		{
			fp_CheckAbort();

			if (!(Found.m_Attribs & EFileAttrib_Directory) || (Found.m_Attribs & EFileAttrib_Link))
				continue;

			CStr DestinationPath = fp_DestinationPath(Found);
			if (fp_IsAllowedToExist(DestinationPath) || fp_IsBelowLink(DestinationPath))
				continue;

			if (!CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory) || CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
				continue;

			CFile::fs_SetAttributes(DestinationPath, EFileAttrib_UnixAttributesValid | gc_OwnerAccess | fp_InstalledPermissions(Found.m_Path, DestinationPath));
		}
	}
#endif

	// Move replacements before diff-copy so it does not read both versions into memory. Forced installation keeps these files when the copy
	// sees them only at the destination.
	void CAppManagerActor::CPackageInstaller::fp_MoveReplacedFiles()
	{
		for (auto &Found : fp_SourceEntries())
		{
			fp_CheckAbort();

			if (!(Found.m_Attribs & EFileAttrib_File) || (Found.m_Attribs & EFileAttrib_Link))
				continue;

			CStr DestinationPath = fp_DestinationPath(Found);
			if (fp_IsAllowedToExist(DestinationPath) || fp_IsBelowLink(DestinationPath))
				continue;

			if (!CFile::fs_FileExists(DestinationPath, EFileAttrib_File) || CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
				continue;

			fp_MoveFile(Found.m_Path, DestinationPath);
		}
	}

	// Diff-copy can read an entire file before calling the change handler. Package files must therefore be readable even when the handler
	// moves them.
	void CAppManagerActor::CPackageInstaller::fp_CopyPackage()
	{
		CFile::fs_DiffCopyFileOrDirectory
			(
				mp_Options.m_Source
				, mp_Options.m_Destination
				, [this](CFile::EDiffCopyChange _Change, CStr const &_From, CStr const &_To, CStr const &_Link) -> CFile::EDiffCopyChangeAction
				{
					return fp_OnCopyChange(_Change, _From, _To);
				}
				, {}
				, 0.0
			)
		;

#ifndef DPlatformFamily_Windows
		for (auto &Source : mp_CopiedFiles)
		{
			fp_CheckAbort();
			CFile::fs_SetAttributes(mp_CopiedFiles.fs_GetKey(Source), EFileAttrib_UnixAttributesValid | fp_InstalledPermissions(Source, mp_CopiedFiles.fs_GetKey(Source)));
		}
#endif
	}

#ifndef DPlatformFamily_Windows
	EFileAttrib CAppManagerActor::CPackageInstaller::fp_InstalledPermissions(CStr const &_Source, CStr const &_Destination) const
	{
		EFileAttrib Permissions = CFile::fs_GetAttributes(_Source) & gc_PackagePermissions;
		if (!fp_IsAllowedToExist(_Destination))
			Permissions &= ~(EFileAttrib_GroupWrite | EFileAttrib_EveryoneWrite);

		return Permissions;
	}
#endif

	// Set the installed mode before moving a file outside the allowed paths. An allowed path skips the direct mode change, but a change
	// to another hard link also changes its mode.
	void CAppManagerActor::CPackageInstaller::fp_MoveFile(CStr const &_Source, CStr const &_Destination) const
	{
#ifndef DPlatformFamily_Windows
		if (!fp_IsAllowedToExist(_Destination) && !CFile::fs_FileExists(_Source, EFileAttrib_Link))
			CFile::fs_SetAttributes(_Source, EFileAttrib_UnixAttributesValid | fp_InstalledPermissions(_Source, _Destination));
#endif
		CFile::fs_AtomicReplaceFile(_Source, _Destination);
	}

	CFile::EDiffCopyChangeAction CAppManagerActor::CPackageInstaller::fp_OnCopyChange(CFile::EDiffCopyChange _Change, CStr const &_Source, CStr const &_Destination)
	{
		fp_CheckAbort();

		// Keep destination-only entries in a forced install. A deletion with a source path is part of replacing an incompatible file type
		// or a changed link.
		if
		(
			mp_Options.m_bForceInstall
			&& _Source.f_IsEmpty()
			&& (_Change == CFile::EDiffCopyChange_DirectoryDeleted || _Change == CFile::EDiffCopyChange_FileDeleted || _Change == CFile::EDiffCopyChange_LinkDeleted)
		)
		{
			return CFile::EDiffCopyChangeAction_Skip;
		}

		if (fp_IsAllowedToExist(_Destination))
		{
			bool bCreated = _Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_DirectoryCreated || _Change == CFile::EDiffCopyChange_LinkCreated;

			if (!mp_Options.m_bMoveSourceFiles || !bCreated || CFile::fs_FileExists(_Destination) || CFile::fs_FileExists(_Destination, EFileAttrib_Link))
				return CFile::EDiffCopyChangeAction_Skip;
		}

		if (mp_Options.m_bMoveSourceFiles && (_Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_FileChanged))
		{
			fp_MoveFile(_Source, _Destination);
			return CFile::EDiffCopyChangeAction_Skip;
		}

#ifndef DPlatformFamily_Windows
		// Reapply the adjusted mode even when diff-copy finds identical contents. An earlier installation may have left broader access.
		if (_Change == CFile::EDiffCopyChange_NoChange)
		{
			CFile::fs_SetAttributes(_Destination, EFileAttrib_UnixAttributesValid | fp_InstalledPermissions(_Source, _Destination));
			return CFile::EDiffCopyChangeAction_Perform;
		}

		if (_Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_FileChanged)
			mp_CopiedFiles[_Destination] = _Source;

		// Use adjusted package mode bits on new directories and keep owner access while filling them. Directory ACLs from extraction are not
		// copied.
		if (_Change == CFile::EDiffCopyChange_DirectoryCreated)
		{
			EFileAttrib Attributes = EFileAttrib_UnixAttributesValid | gc_OwnerAccess | fp_InstalledPermissions(_Source, _Destination);
			CFile::fs_CreateDirectory(_Destination, Attributes, EFileAttrib_UnixAttributesValid | gc_OwnerAccess);

			// Restore the requested mode after directory creation applies the umask.
			CFile::fs_SetAttributes(_Destination, Attributes);

			return CFile::EDiffCopyChangeAction_Skip;
		}
#endif

		if (_Change == CFile::EDiffCopyChange_DirectoryDeleted)
		{
			if (CStr Error = fp_DirectoryReplacementError(_Destination); !Error.f_IsEmpty())
				DMibError(Error);
		}

		return CFile::EDiffCopyChangeAction_Perform;
	}

	void CAppManagerActor::CPackageInstaller::fp_CheckExecutable()
	{
		CStr ExcutableFile = fg_Format("{}/{}", mp_Options.m_Destination, mp_Options.m_Settings.m_Executable);

		// Allow an executable link in guest-managed storage because its target may exist only inside the guest.
		bool bLink = mp_Options.m_bEnvironmentManagedStorage && CFile::fs_FileExists(ExcutableFile, EFileAttrib_Link) && (CFile::fs_GetAttributesOnLink(ExcutableFile) & EFileAttrib_Link);
		if
		(
			!bLink
			&& !CFile::fs_FileExists
			(
				ExcutableFile
#ifdef DPlatformFamily_Windows
				, EFileAttrib_File
#else
				, EFileAttrib_Executable
#endif
			)
		)
		{
			DMibError(fg_Format("Executable file '{}' does not exist or does not have the executable flag set", ExcutableFile));
		}
	}

	// The directory of an application, and of each child application in it, can have directories for environments and VM images. A package can have files and
	// deeper directories with these names.
	bool CAppManagerActor::CPackageInstaller::fsp_IsInEnvironmentStorage(CStr const &_RelativePath, bool _bDirectory)
	{
		auto Components = _RelativePath.f_Split("/");
		for (umint iComponent = 0; iComponent < fg_Min(Components.f_GetLen(), umint(2)); ++iComponent)
		{
			CStr Component = fg_AppManager_FoldFileName(Components[iComponent]);
			bool bDirectory = _bDirectory || iComponent + 1 < Components.f_GetLen();
			if (bDirectory && (Component == fg_AppManager_FoldFileName(mcp_pEnvironmentStorageDirectory) || Component == fg_AppManager_FoldFileName(mcp_pVMImagesDirectory)))
				return true;
		}

		return false;
	}

	TCVector<CStr> CAppManagerActor::CPackageInstaller::fp_FinishFiles()
	{
		CFile::CFindFilesOptions FindOptions(mp_Options.m_Destination + "/*", true);
		FindOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link | EFileAttrib_FindDirectoryLast;
		FindOptions.m_fCheckAbort = [this]
			{
				fp_CheckAbort();
			}
		;

		auto Files = CFile::fs_FindFiles(FindOptions);

		fsp_SetApplicationDirectoryAttributes(mp_Options.m_Destination);

		// A forced install can record destination-only files as package files, so a later update can remove them. Exclude allowed paths
		// such as .home and the storage of environments.
		TCVector<CStr> InstalledFiles;
		umint PrefixLen = mp_Options.m_Destination.f_GetLen() + 1;
		for (auto &File : Files)
		{
			fp_CheckAbort();

			if (fp_IsAllowedToExist(File.m_Path) || fsp_IsInEnvironmentStorage(File.m_Path.f_Extract(PrefixLen), (File.m_Attribs & EFileAttrib_Directory) != 0))
				continue;

			// Ownership and mode changes can follow a link. Leave the link target untouched, including targets that exist only on another
			// platform.
			if (File.m_Attribs & EFileAttrib_Link)
			{
				InstalledFiles.f_Insert(File.m_Path.f_Extract(PrefixLen));
				continue;
			}

			if (!mp_Options.m_Settings.m_RunAsUser.f_IsEmpty())
				CFile::fs_SetOwner(File.m_Path, mp_Options.m_pUniqueUserGroup->f_GetUser(mp_Options.m_Settings.m_RunAsUser));
			if (!mp_Options.m_Settings.m_RunAsGroup.f_IsEmpty())
				CFile::fs_SetGroup(File.m_Path, mp_Options.m_pUniqueUserGroup->f_GetGroup(mp_Options.m_Settings.m_RunAsGroup));

			fsp_UpdateAttributes(File.m_Path);

			InstalledFiles.f_Insert(File.m_Path.f_Extract(PrefixLen));
		}

		return InstalledFiles;
	}
}
