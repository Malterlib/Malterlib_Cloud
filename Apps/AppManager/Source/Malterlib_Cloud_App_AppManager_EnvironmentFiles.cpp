// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	// Reports whether a directory component below _Directory on the path to _File is a link.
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

	// Deletes the old entry itself, including a link, but leaves entries below a link and directories that are not empty. Windows treats every
	// reparse point as a link.
	void fg_AppManager_DeleteApplicationFile(NStr::CStr const &_Directory, NStr::CStr const &_File)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		CStr FullPath = _Directory / _File;

		if (fg_AppManager_HasLinkedParent(_Directory, _File))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Keeping old application file '{}', which is below a link", FullPath);
			return;
		}

		if (CFile::fs_FileExists(FullPath, EFileAttrib_Link))
			CFile::fs_DeleteFile(FullPath);
		else if (CFile::fs_FileExists(FullPath, EFileAttrib_Directory))
		{
			// Attempt removal without listing first. A nonempty directory can contain any number of application-created files.
			try
			{
				CFile::fs_DeleteDirectory(FullPath);
			}
			catch (CExceptionFile const &_Exception)
			{
				[[maybe_unused]] auto &Exception = _Exception;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Kept old application directory '{}': {}", FullPath, Exception);
			}
		}
		else if (CFile::fs_FileExists(FullPath, EFileAttrib_File))
			CFile::fs_DeleteFile(FullPath);
	}

	// Creates real directories below _Directory. Replace linked components so later writes cannot follow them elsewhere.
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

	// Replaces _OldFiles in _Directory with staged entries from _SourceDirectory and returns the entries of _Files actually installed. The lists
	// are relative to their respective roots. Check linked parents at lookup time below _Directory and, for staging outside the application,
	// below _SourceDirectory. These checks do not cover links at or above the roots.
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

		// An update script can replace staged parent directories with links to files owned by another account. Do not move those targets into
		// the application directory.
		CStr LinkCheckRoot = _SourceDirectory;
		CStr SourcePrefix;
		if (_SourceDirectory.f_StartsWith(_Directory + "/"))
		{
			LinkCheckRoot = _Directory;
			SourcePrefix = _SourceDirectory.f_Extract(_Directory.f_GetLen() + 1) + "/";
		}

		for (auto &File : _Files)
		{
			if (fg_AppManager_HasLinkedParent(LinkCheckRoot, SourcePrefix + File))
				DMibError(fg_Format("The unpacked application file '{}' is below a link", File));
		}

		NContainer::TCSet<CStr> OldFiles;
		for (auto &File : _OldFiles)
			OldFiles[File];

		// Before deleting old entries, reject an application file at a path needed as a directory. Tracked old files and paths below a linked
		// parent do not block replacement. File identity recognizes an old file under different casing. Entries absent from the source after
		// update scripts run install nothing.
		auto fIsOldFileSpelledOtherwise = [&](CStr const &_DestinationPath)
			{
				// Ignore old paths below links because cleanup leaves them in place. The identity check assumes a match is another spelling of
				// the tracked path. A separate hard link also matches and can leave the destination occupied after cleanup.
				for (auto &OldFile : _OldFiles)
				{
					if (!CFile::fs_FileExists(_Directory / OldFile, EFileAttrib_File | EFileAttrib_Link) || fg_AppManager_HasLinkedParent(_Directory, OldFile))
						continue;

					if (CFile::fs_GetUniqueIdentifierOnLink(_Directory / OldFile) == CFile::fs_GetUniqueIdentifierOnLink(_DestinationPath))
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

			for (CStr Path = bDirectory ? File : CStr(CFile::fs_GetPath(File)); !Path.f_IsEmpty(); Path = CFile::fs_GetPath(Path))
			{
				if (OldFiles.f_FindEqual(Path) || fg_AppManager_HasLinkedParent(_Directory, Path))
					continue;

				CStr DestinationPath = _Directory / Path;
				if (CFile::fs_FileExists(DestinationPath, EFileAttrib_File) && !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link) && !fIsOldFileSpelledOtherwise(DestinationPath))
					DMibError(fg_Format("The application file '{}' is where the update has a directory", Path));
			}
		}

		for (auto &File : _OldFiles)
			fg_AppManager_DeleteApplicationFile(_Directory, File);

#ifndef DPlatformFamily_Windows
		// Preserve permissions on a directory retained from the old version because the application may have restricted access to its data.
		NContainer::TCSet<CStr> KeptDirectories;
		for (auto &File : _Files)
		{
			CStr DestinationPath = _Directory / File;
			if (CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory) && !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link) && !fg_AppManager_HasLinkedParent(_Directory, File))
				KeptDirectories[File];
		}
#endif

#ifdef DPlatformFamily_Windows
		if (CSystem::ms_PlatformVersion <= 10'0'017763)
			NSys::fg_Thread_Sleep(5.0); // Delay the first rename to work around access-denied errors on older Windows versions.
#endif

		NContainer::TCVector<CStr> Installed;
		for (auto &File : _Files)
		{
			CStr SourcePath = _SourceDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link))
			{
				// Refuse an application file at a package directory path so a later update cannot delete it as a package entry. Create real
				// parents before checking to avoid reading through links.
				if (CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				{
					fg_AppManager_CreateApplicationDirectory(_Directory, CFile::fs_GetPath(File));

					CStr DestinationPath = _Directory / File;
					if (CFile::fs_FileExists(DestinationPath, EFileAttrib_File) && !CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
						DMibError(fg_Format("The application file '{}' is where the update has a directory", File));

					fg_AppManager_CreateApplicationDirectory(_Directory, File);
#ifndef DPlatformFamily_Windows
					// Preserve the normalized package permissions, which may restrict access by other accounts.
					if (!KeptDirectories.f_FindEqual(File))
						CFile::fs_SetAttributes(DestinationPath, (CFile::fs_GetAttributes(SourcePath) & ~EFileAttrib_Directory) | EFileAttrib_UnixAttributesValid);
#endif
					Installed.f_Insert(File);
				}
				continue;
			}

			// A move replaces a link at the destination itself without following it.
			fg_AppManager_CreateApplicationDirectory(_Directory, CFile::fs_GetPath(File));
			CFile::fs_AtomicReplaceFile(SourcePath, _Directory / File);
			Installed.f_Insert(File);
		}

		return Installed;
	}
}
