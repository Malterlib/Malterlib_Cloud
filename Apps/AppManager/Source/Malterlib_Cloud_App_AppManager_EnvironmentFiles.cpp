// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/File/FileBeneath>

#ifndef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/PosixErrNo>
#	include <stdlib.h>
#	include <sys/stat.h>
#endif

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
	// reparse point as a link. The installed list doesn't record whether an entry was a directory; applications don't put their own files at
	// paths of their package's entries.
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

	// Gives _Directory, the listed relative entries and their parent directories the requested owner and group. An empty name preserves that
	// part of ownership. _LinkDirectory can be _Directory or its parent application directory. On POSIX, resolve its entire path and skip links
	// below the resolved root. Ownership changes are unsupported on Windows.
	void fg_AppManager_SetApplicationDirectoryOwners
		(
			NStr::CStr const &_LinkDirectory
			, NStr::CStr const &_Directory
			, NContainer::TCSet<NStr::CStr> const &_RelativeDirectories
			, NStr::CStr const &_User
			, NStr::CStr const &_Group
			, NAtomic::TCAtomic<bool> const *_pAbort
		)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		if (_User.f_IsEmpty() && _Group.f_IsEmpty())
			return;

		CStr Prefix;
		if (_Directory != _LinkDirectory)
		{
			if (!_Directory.f_StartsWith(_LinkDirectory + "/"))
				DMibError("The application directory '{}' is not in '{}'"_f << _Directory << _LinkDirectory);

			Prefix = _Directory.f_Extract(_LinkDirectory.f_GetLen() + 1);
		}

#ifdef DPlatformFamily_Windows
		CStr Directory = _LinkDirectory;
		for (umint iLink = 0; CFile::fs_FileExists(Directory, EFileAttrib_Link); ++iLink)
		{
			if (iLink == 32)
				DMibError("The application directory '{}' is a chain of too many links"_f << _LinkDirectory);

			CStr Target = CFile::fs_ResolveSymbolicLink(Directory);
			Directory = CFile::fs_IsPathAbsolute(Target) ? Target : CStr(CFile::fs_GetPath(Directory) + "/" + Target);
		}
#else
		// realpath resolves links before processing .. in the remaining path. Text normalization could select a different directory.
		CStr Directory;
		{
			ch8 *pResolved = realpath(_LinkDirectory.f_GetStr(), nullptr);
			if (!pResolved)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("realpath('{}') when resolving the application directory") << _LinkDirectory, errno));

			Directory = pResolved;
			free(pResolved);
		}
#endif

		auto fCheckAbort = [&]
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The update of the application file owners was aborted");
			}
		;

		NContainer::TCSet<CStr> Directories;
		Directories[Prefix];
		for (auto &RelativeDirectory : _RelativeDirectories)
		{
			fCheckAbort();

			CStr Relative = Prefix;
			if (!RelativeDirectory.f_IsEmpty())
				Relative = Prefix.f_IsEmpty() ? RelativeDirectory : CStr(Prefix / RelativeDirectory);

			// Real parent directories can still change owner when a child is linked.
			bool bLinked = true;
			for (CStr Path = Relative; Path != Prefix && !Path.f_IsEmpty(); Path = CFile::fs_GetPath(Path))
			{
				if (bLinked)
					bLinked = fg_AppManager_HasLinkedParent(Directory, Path + "/");

				if (!bLinked)
					Directories[Path];
			}
		}

		for (auto &Path : Directories)
		{
			fCheckAbort();

			CFileBeneath::fs_SetOwnerAndGroup(Directory, Path, _User, _Group);
		}
	}

#ifndef DPlatformFamily_Windows
	// Reports whether a regular file needs the requested ownership. Empty names preserve that part of ownership. Skip files already correct or
	// with other hard links. On Linux, changing owner clears file capabilities and hard links may extend outside the application.
	bool fg_AppManager_ApplicationFileNeedsOwners(NStr::CStr const &_Path, NStr::CStr const &_User, NStr::CStr const &_Group)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		struct stat Stat;
		if (::lstat(_Path.f_GetStr(), &Stat) != 0)
			DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lstat('{}') when checking the owner of an application file") << _Path, errno));

		if (!S_ISREG(Stat.st_mode))
			return false;

		bool bChangeUser = !_User.f_IsEmpty() && CFile::fs_GetOwnerOnLink(_Path) != _User;
		bool bChangeGroup = !_Group.f_IsEmpty() && CFile::fs_GetGroupOnLink(_Path) != _Group;
		if (!bChangeUser && !bChangeGroup)
			return false;

		if (Stat.st_nlink > 1)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Keeping the owner of application file '{}', which has other links", _Path);
			return false;
		}

		return true;
	}
#endif

	// Returns an empty path for a missing or linked low-port executable or a linked parent. setcap resolves the path again, so the check can
	// only reject links present during lookup. Packages name their low-port executables by their real paths, not through links in the package.
	NStr::CStr fg_AppManager_LowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		CStr Path = _Directory / _Executable;
		if (fg_AppManager_HasLinkedParent(_Directory, _Executable) || CFile::fs_FileExists(Path, EFileAttrib_Link))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Not setting the capabilities of the low port executable '{}', which is a link or below one", Path);
			return {};
		}

		if (!CFile::fs_FileExists(Path, EFileAttrib_File))
			return {};

		return Path;
	}

	// Replaces _OldFiles in _Directory with staged entries from _SourceDirectory and returns the entries of _Files actually installed. The lists
	// are relative to their respective roots. Check linked parents at lookup time below _Directory and, for staging outside the application,
	// below _SourceDirectory. These checks do not cover links at or above the roots. Setting *_pAbort ends the replacement with an error before
	// the next entry, which leaves the files incomplete, as a crash during the replacement does.
	auto fg_AppManager_ReplaceApplicationFiles
		(
			NStr::CStr const &_Directory
			, NStr::CStr const &_SourceDirectory
			, NContainer::TCVector<NStr::CStr> const &_OldFiles
			, NContainer::TCVector<NStr::CStr> const &_Files
			, NAtomic::TCAtomic<bool> const *_pAbort
		)
		-> NContainer::TCVector<NStr::CStr>
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		auto fCheckAbort = [&]
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The replacement of the application files was aborted");
			}
		;

		// An update script can replace staged parent directories with links to files owned by another account. Do not move those targets into
		// the application directory.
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

		// An update script can also replace a listed staged directory with a link, which installs as that link, so the entries listed below it
		// install nothing.
		NContainer::TCVector<CStr> Files;
		for (auto &File : _Files)
		{
			fCheckAbort();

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

		NContainer::TCSet<CStr> OldFiles;
		for (auto &File : _OldFiles)
			OldFiles[File];

		// Before deleting old entries, reject an application file at a path needed as a directory. Tracked old files and paths below a linked
		// parent do not block replacement. File identity recognizes an old file under different casing. Entries absent from the source after
		// update scripts run install nothing.
		auto fIsOldFileSpelledOtherwise = [&](CStr const &_DestinationPath)
			{
				// Ignore old paths below links because cleanup leaves them in place, and old links, which are never another spelling of a regular
				// file and which Windows would follow. The identity check assumes a match is another spelling of the tracked path. A separate
				// hard link also matches and can leave the destination occupied after cleanup.
				for (auto &OldFile : _OldFiles)
				{
					fCheckAbort();

					CStr OldPath = _Directory / OldFile;
					if (!CFile::fs_FileExists(OldPath, EFileAttrib_File) || CFile::fs_FileExists(OldPath, EFileAttrib_Link) || fg_AppManager_HasLinkedParent(_Directory, OldFile))
						continue;

					if (CFile::fs_GetUniqueIdentifierOnLink(OldPath) == CFile::fs_GetUniqueIdentifierOnLink(_DestinationPath))
						return true;
				}

				return false;
			}
		;

		auto fIsRealDirectory = [&](CStr const &_File)
			{
				CStr Path = _Directory / _File;
				return CFile::fs_FileExists(Path, EFileAttrib_Directory) && !CFile::fs_FileExists(Path, EFileAttrib_Link) && !fg_AppManager_HasLinkedParent(_Directory, _File);
			}
		;

		for (auto &File : Files)
		{
			fCheckAbort();

			CStr SourcePath = _SourceDirectory / File;
			bool bDirectory = !CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory);
			if (!bDirectory && !CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link))
				continue;

			// A file or link replaces a directory by a rename, which fails unless the cleanup deleted the directory, so it must be an old entry
			// that holds only old entries at any depth. Linked subdirectories are not entered because the cleanup deletes them as links. A package
			// keeps the spelling of a directory that becomes a file, and its directories are writable by the AppManager.
			if (!bDirectory && fIsRealDirectory(File))
			{
				bool bDeleted = OldFiles.f_FindEqual(File) != nullptr;

				CFile::CFindFilesOptions FindOptions(_Directory / File / "*", true);
				FindOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
				FindOptions.m_fCheckAbort = fCheckAbort;

				for (auto &Found : CFile::fs_FindFiles(FindOptions))
				{
					fCheckAbort();
					bDeleted = bDeleted && OldFiles.f_FindEqual(CFile::fs_MakePathRelative(Found.m_Path, _Directory));
				}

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

		NContainer::TCSet<CStr> NewDirectories;
		for (auto &File : Files)
		{
			fCheckAbort();

			CStr SourcePath = _SourceDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				NewDirectories[File];
		}

		// Keep an old directory that the new version also has, so that permissions the application gave it remain.
		for (auto &File : _OldFiles)
		{
			fCheckAbort();

			if (NewDirectories.f_FindEqual(File) && fIsRealDirectory(File))
				continue;

			fg_AppManager_DeleteApplicationFile(_Directory, File);
		}

#ifndef DPlatformFamily_Windows
		// Preserve permissions on a directory retained from the old version because the application may have restricted access to its data. The
		// modes of the old package aren't recorded, so a mode that the new package changes for a retained directory doesn't apply.
		NContainer::TCSet<CStr> KeptDirectories;
		for (auto &File : Files)
		{
			fCheckAbort();

			if (fIsRealDirectory(File))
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
			fCheckAbort();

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
