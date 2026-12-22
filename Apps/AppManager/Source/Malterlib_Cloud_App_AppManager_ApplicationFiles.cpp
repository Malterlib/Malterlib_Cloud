// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	bool fg_AppManager_HasLinkedParent(NStr::CStr const &_Directory, NStr::CStr const &_File)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		auto Components = _File.f_Split("/");

		CStr Path = _Directory;
		for (umint iComponent = 0; iComponent + 1 < Components.f_GetLen(); ++iComponent)
		{
			Path = Path / Components[iComponent];
			if (CFile::fs_FileExists(Path, EFileAttrib_Link))
				return true;
		}

		return false;
	}

	bool fg_AppManager_IsInPrivateDirectory(NStr::CStr const &_File)
	{
		for (auto pDirectory : {".home", ".tmp"})
		{
			if (_File == pDirectory || _File.f_StartsWith(NStr::CStr(pDirectory) + "/"))
				return true;
		}

		return false;
	}

	// Remove the entry itself. Leave children of linked directories and nonempty directories in place. Windows treats all reparse points as
	// links. The installed path list does not distinguish files from directories.
	void fg_AppManager_DeleteApplicationFile(NStr::CStr const &_Directory, NStr::CStr const &_File)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		CStr FullPath = _Directory / _File;

		if (fg_AppManager_HasLinkedParent(_Directory, _File))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Keeping old application entry '{}' because a parent directory is a link", FullPath);
			return;
		}

		if (CFile::fs_FileExists(FullPath, EFileAttrib_Link))
			CFile::fs_DeleteFile(FullPath);
		else if (CFile::fs_FileExists(FullPath, EFileAttrib_Directory))
		{
			// Let the filesystem test whether the directory is empty. Listing its contents would add work and could race with new files.
			try
			{
				CFile::fs_DeleteDirectory(FullPath);
			}
			catch (CExceptionFile const &_Exception)
			{
				[[maybe_unused]] auto &Exception = _Exception;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Could not remove old application directory '{}'. {}", FullPath, Exception);
			}
		}
		else if (CFile::fs_FileExists(FullPath, EFileAttrib_File))
			CFile::fs_DeleteFile(FullPath);
	}

	// Replace linked parent components before writing under the destination directory.
	void fg_AppManager_CreateApplicationDirectory(NStr::CStr const &_Directory, NStr::CStr const &_RelativeDirectory)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		CStr Path = _Directory;
		for (auto &Component : _RelativeDirectory.f_Split("/"))
		{
			if (Component.f_IsEmpty())
				continue;

			Path = Path / Component;

			if (CFile::fs_FileExists(Path, EFileAttrib_Link))
				CFile::fs_DeleteFile(Path);

			if (!CFile::fs_FileExists(Path, EFileAttrib_Directory))
				CFile::fs_CreateDirectory(Path);
		}
	}

	namespace
	{
		bool fg_IsRealDirectory(NStr::CStr const &_Directory, NStr::CStr const &_File)
		{
			using namespace NMib::NStr;
			using namespace NMib::NFile;

			CStr Path = _Directory / _File;
			return CFile::fs_FileExists(Path, EFileAttrib_Directory) && !CFile::fs_FileExists(Path, EFileAttrib_Link) && !fg_AppManager_HasLinkedParent(_Directory, _File);
		}

		bool fg_PrivateEntryInTheWay(NStr::CStr const &_Directory, NStr::CStr const &_SourceDirectory, NStr::CStr const &_File)
		{
			using namespace NMib::NStr;
			using namespace NMib::NFile;

			for (CStr Parent = CFile::fs_GetPath(_File); !Parent.f_IsEmpty(); Parent = CFile::fs_GetPath(Parent))
			{
				if (CFile::fs_FileExists(_Directory / Parent, EFileAttrib_Link | EFileAttrib_File))
					return true;
			}

			CStr SourcePath = _SourceDirectory / _File;
			bool bDirectory = CFile::fs_FileExists(SourcePath, EFileAttrib_Directory) && !CFile::fs_FileExists(SourcePath, EFileAttrib_Link);
			if (bDirectory)
				return CFile::fs_FileExists(_Directory / _File, EFileAttrib_Link | EFileAttrib_File);

			if (CFile::fs_FileExists(_Directory / _File, EFileAttrib_Link) && !CFile::fs_FileExists(SourcePath, EFileAttrib_Link))
				return true;

			return fg_IsRealDirectory(_Directory, _File);
		}

		auto fg_FindFilesToInstall(NStr::CStr const &_Directory, NStr::CStr const &_SourceDirectory, NContainer::TCVector<NStr::CStr> const &_Files) -> NContainer::TCVector<NStr::CStr>
		{
			using namespace NMib::NStr;
			using namespace NMib::NFile;

			// Check staged paths for linked parents during lookup. The later move resolves each source path again.
			CStr LinkCheckRoot = _SourceDirectory;
			CStr SourcePrefix;
			if (_SourceDirectory.f_StartsWith(_Directory + "/"))
			{
				LinkCheckRoot = _Directory;
				SourcePrefix = _SourceDirectory.f_Extract(_Directory.f_GetLen() + 1) + "/";
			}

			NContainer::TCSet<CStr> ListedFiles;
			for (auto &File : _Files)
				ListedFiles[File];

			// A listed directory replaced by a link installs as a link. Skip the entries that the package listed below it.
			NContainer::TCVector<CStr> Files;
			for (auto &File : _Files)
			{
				if (!fg_AppManager_HasLinkedParent(LinkCheckRoot, SourcePrefix + File))
				{
					Files.f_Insert(File);
					continue;
				}

				bool bBelowListedLink = false;
				if (!fg_AppManager_HasLinkedParent(LinkCheckRoot, SourcePrefix))
				{
					auto Components = File.f_Split("/");
					CStr Path;
					for (umint iComponent = 0; iComponent + 1 < Components.f_GetLen(); ++iComponent)
					{
						Path = Path.f_IsEmpty() ? Components[iComponent] : CStr(Path / Components[iComponent]);
						if (CFile::fs_FileExists(_SourceDirectory / Path, EFileAttrib_Link))
						{
							bBelowListedLink = ListedFiles.f_FindEqual(Path) != nullptr;
							break;
						}
					}
				}

				if (!bBelowListedLink)
					DMibError(fg_Format("The unpacked application file '{}' is below a link", File));
			}

			return Files;
		}

		auto fg_CheckFileConflicts
			(
				NStr::CStr const &_Directory
				, NStr::CStr const &_SourceDirectory
				, NContainer::TCVector<NStr::CStr> const &_OldFiles
				, NContainer::TCVector<NStr::CStr> const &_Files
			)
			-> void
		{
			using namespace NMib::NStr;
			using namespace NMib::NFile;

			NContainer::TCSet<CStr> OldFiles;
			for (auto &File : _OldFiles)
				OldFiles[File];

			// Compare file identities to recognize an installed path spelled with different case. Ignore staged entries removed by update
			// scripts.
			auto fIsOldFileSpelledOtherwise = [&](CStr const &_DestinationPath)
				{
					// Cleanup skips old paths below links, so those paths cannot qualify. A distinct hard link has the same file identity
					// and can still leave the destination occupied.
					for (auto &OldFile : _OldFiles)
					{
						CStr OldPath = _Directory / OldFile;
						if (!CFile::fs_FileExists(OldPath, EFileAttrib_File) || CFile::fs_FileExists(OldPath, EFileAttrib_Link) || fg_AppManager_HasLinkedParent(_Directory, OldFile))
							continue;

						if (CFile::fs_GetUniqueIdentifierOnLink(OldPath) == CFile::fs_GetUniqueIdentifierOnLink(_DestinationPath))
							return true;
					}

					return false;
				}
			;

			for (auto &File : _Files)
			{
				CStr SourcePath = _SourceDirectory / File;
				bool bDirectory = !CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory);
				if (!bDirectory && !CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link))
					continue;

				// A rename can replace a directory only after cleanup removes it. Require the directory and all its descendants to be
				// tracked package entries. Treat linked subdirectories as entries and leave their targets alone.
				if (!bDirectory && fg_IsRealDirectory(_Directory, File))
				{
					bool bDeleted = OldFiles.f_FindEqual(File) != nullptr;

					CFile::CFindFilesOptions FindOptions(_Directory / File / "*", true);
					FindOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;

					for (auto &Found : CFile::fs_FindFiles(FindOptions))
						bDeleted = bDeleted && OldFiles.f_FindEqual(CFile::fs_MakePathRelative(Found.m_Path, _Directory));

					if (!bDeleted)
						DMibError(fg_Format("The application directory '{}' is where the update has a file", File));
				}

				for (CStr Path = bDirectory ? File : CStr(CFile::fs_GetPath(File)); !Path.f_IsEmpty(); Path = CFile::fs_GetPath(Path))
				{
					if (OldFiles.f_FindEqual(Path) || fg_AppManager_HasLinkedParent(_Directory, Path))
						continue;

					CStr DestinationPath = _Directory / Path;
					if (CFile::fs_FileExists(DestinationPath, EFileAttrib_File) && !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link) && !fIsOldFileSpelledOtherwise(DestinationPath))
						DMibError(fg_Format("The application file '{}' is where the update has a directory", Path));
				}
			}
		}
	}

	// Old-file cleanup skips .home and .tmp, but a compatible staged entry can still replace a private file.
	auto fg_AppManager_ReplaceApplicationFiles
		(
			NStr::CStr const &_Directory
			, NStr::CStr const &_SourceDirectory
			, NContainer::TCVector<NStr::CStr> const &_OldFiles
			, NContainer::TCVector<NStr::CStr> const &_Files
		)
		-> NContainer::TCVector<NStr::CStr>
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		NContainer::TCVector<CStr> OldFiles;
		for (auto &File : _OldFiles)
		{
			if (!fg_AppManager_IsInPrivateDirectory(File))
				OldFiles.f_Insert(File);
		}

		NContainer::TCVector<CStr> Files;
		for (auto &File : fg_FindFilesToInstall(_Directory, _SourceDirectory, _Files))
		{
			if (fg_AppManager_IsInPrivateDirectory(File))
			{
				if (fg_PrivateEntryInTheWay(_Directory, _SourceDirectory, File))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Skipping package entry '{}' because it conflicts with an existing application entry", File);
					continue;
				}
			}

			Files.f_Insert(File);
		}

		fg_CheckFileConflicts(_Directory, _SourceDirectory, OldFiles, Files);

		NContainer::TCSet<CStr> NewDirectories;
		for (auto &File : Files)
		{
			CStr SourcePath = _SourceDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				NewDirectories[File];
		}

		for (auto &File : OldFiles)
		{
			if (NewDirectories.f_FindEqual(File) && fg_IsRealDirectory(_Directory, File))
				continue;

			fg_AppManager_DeleteApplicationFile(_Directory, File);
		}

#ifndef DPlatformFamily_Windows
		NContainer::TCSet<CStr> KeptDirectories;
		for (auto &File : Files)
		{
			if (fg_IsRealDirectory(_Directory, File))
				KeptDirectories[File];
		}
#endif

#ifdef DPlatformFamily_Windows
		if (CSystem::ms_PlatformVersion <= 10'0'017763)
			NSys::fg_Thread_Sleep(5.0); // Delay the first rename to work around access-denied errors on older Windows versions.
#endif

		NContainer::TCVector<CStr> Installed;
		for (auto &File : Files)
		{
			CStr SourcePath = _SourceDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link))
			{
				// Check again after replacing linked parents. Recording an existing application file as a package directory could make the
				// next update delete it.
				if (CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				{
					fg_AppManager_CreateApplicationDirectory(_Directory, CFile::fs_GetPath(File));

					CStr DestinationPath = _Directory / File;
					if (CFile::fs_FileExists(DestinationPath, EFileAttrib_File) && !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
						DMibError(fg_Format("The application file '{}' is where the update has a directory", File));

					fg_AppManager_CreateApplicationDirectory(_Directory, File);
#ifndef DPlatformFamily_Windows
					if (!KeptDirectories.f_FindEqual(File))
						CFile::fs_SetAttributes(DestinationPath, (CFile::fs_GetAttributes(SourcePath) & ~EFileAttrib_Directory) | EFileAttrib_UnixAttributesValid);
#endif
					Installed.f_Insert(File);
				}
				continue;
			}

			fg_AppManager_CreateApplicationDirectory(_Directory, CFile::fs_GetPath(File));
			CFile::fs_AtomicReplaceFile(SourcePath, _Directory / File);
			Installed.f_Insert(File);
		}

		return Installed;
	}
}
