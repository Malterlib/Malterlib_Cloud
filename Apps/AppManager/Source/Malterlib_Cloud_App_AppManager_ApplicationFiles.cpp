// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/File/FileBeneath>

#ifdef DPlatformFamily_Windows
#	include <Windows.h>
#	include <AclAPI.h>
#	include <Mib/Core/PlatformSpecific/WindowsError>
#	include <Mib/Core/PlatformSpecific/WindowsFilePath>
#else
#	include <Mib/Core/PlatformSpecific/PosixErrNo>
#	include <stdlib.h>
#	include <sys/stat.h>
#endif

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

	// The file systems of macOS and Windows usually ignore case. Reserved names are compared without case there, also on a volume that does not.
	NStr::CStr fg_AppManager_FoldFileName(NStr::CStr const &_File)
	{
#ifdef DPlatformFamily_Linux
		return _File;
#elif defined(DPlatformFamily_Windows)
		return _File.f_LowerCase().f_TrimRight("."); // Windows ignores periods at the end of a name
#else
		return _File.f_LowerCase();
#endif
	}

	bool fg_AppManager_IsInPrivateDirectory(NStr::CStr const &_File)
	{
		NStr::CStr File = fg_AppManager_FoldFileName(_File);
		for (auto pDirectory : {".home", ".tmp"})
		{
			if (File == pDirectory || File.f_StartsWith(NStr::CStr(pDirectory) + "/"))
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

#ifndef DPlatformFamily_Windows
	// Preserve listed files or directory subtrees only if their path below the storage root contains no links. Keep their parent directories
	// and delete other entries. Return whether any listed path qualified for preservation.
	auto fg_AppManager_DeleteEnvironmentFiles
		(
			NStr::CStr const &_StorageDirectory
			, NContainer::TCSet<NStr::CStr> const &_KeptEntries
			, NFunction::TCFunctionNoAlloc<void ()> const &_fCheckAbort
		)
		-> bool
	{
		using namespace NMib::NStr;

		NContainer::TCSet<NStr::CStr> KeptPaths;
		for (auto &File : _KeptEntries)
		{
			CStr FullPath = _StorageDirectory / File;
			if (fg_AppManager_HasLinkedParent(_StorageDirectory, File) || NFile::CFile::fs_FileExists(FullPath, NFile::EFileAttrib_Link))
				continue;

			if (!NFile::CFile::fs_FileExists(FullPath, NFile::EFileAttrib_File | NFile::EFileAttrib_Directory))
				continue;

			for (NStr::CStr Path = File; !Path.f_IsEmpty(); Path = NFile::CFile::fs_GetPath(Path))
				KeptPaths[Path];
		}

		auto fDelete = [&](auto &&_fDelete, NStr::CStr const &_Directory) -> void
			{
				for (auto &Entry : NFile::CFileBeneath::fs_ListDirectory(_StorageDirectory, _Directory))
				{
					NStr::CStr Path = _Directory.f_IsEmpty() ? Entry.m_Name : NStr::CStr(_Directory / Entry.m_Name);
					if (!KeptPaths.f_FindEqual(Path))
						NFile::CFileBeneath::fs_DeleteRecursive(_StorageDirectory, Path, _fCheckAbort);
					else if (!_KeptEntries.f_FindEqual(Path))
						_fDelete(_fDelete, Path);
				}
			}
		;
		fDelete(fDelete, "");

		return !KeptPaths.f_IsEmpty();
	}
#endif

	namespace
	{
		// The application directory itself can be a link that the administrator made.
		NStr::CStr fg_ResolveApplicationDirectory(NStr::CStr const &_Directory)
		{
			using namespace NMib::NStr;

#ifdef DPlatformFamily_Windows
			if (!NMib::NFile::CFile::fs_FileExists(_Directory, NMib::NFile::EFileAttrib_Link))
				return _Directory;

			HANDLE pDirectory = CreateFileW
				(
					NMib::NFile::NPlatform::fg_ConvertToWindowsPathLocal(_Directory)
					, FILE_READ_ATTRIBUTES
					, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
					, nullptr
					, OPEN_EXISTING
					, FILE_FLAG_BACKUP_SEMANTICS
					, nullptr
				)
			;
			DWORD Error = pDirectory == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
			auto Cleanup = g_OnScopeExit / [&]
				{
					if (pDirectory != INVALID_HANDLE_VALUE)
						CloseHandle(pDirectory);
				}
			;

			auto fGetPath = [&](DWORD _VolumeName) -> CStr
				{
					constexpr DWORD c_MaxPath = NMib::NFile::NPlatform::gc_MaxWindowsPath;
					CWStr Path;
					DWORD nCharacters = GetFinalPathNameByHandleW(pDirectory, Path.f_GetStr(c_MaxPath), c_MaxPath, _VolumeName);
					if (!nCharacters || nCharacters >= c_MaxPath)
					{
						Error = GetLastError();
						return {};
					}

					Path.f_SetStrLen(nCharacters);

					return Path;
				}
			;

			CStr Resolved;
			if (!Error)
			{
				Resolved = NMib::NFile::NPlatform::fg_ConvertFromWindowsPath(fGetPath(VOLUME_NAME_DOS));

				// A volume that is mounted in the directory and has no drive letter can only be named by itself.
				if (Resolved.f_IsEmpty() || NMib::NFile::CFile::fs_FileExists(Resolved, NMib::NFile::EFileAttrib_Link))
					Resolved = fGetPath(VOLUME_NAME_GUID).f_ReplaceChar('\\', '/').f_Replace("//?/", "//./").f_TrimRight("/");
			}

			if (Resolved.f_IsEmpty())
				DMibError("Could not resolve the application directory '{}': {}"_f << _Directory << NMib::NPlatform::fg_Win32_GetLastErrorStr(Error));

			return Resolved;
#else
			// Keep realpath resolution because a linked component can affect how a later .. resolves.
			ch8 *pResolved = realpath(_Directory.f_GetStr(), nullptr);
			if (!pResolved)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("realpath('{}') when resolving the application directory") << _Directory, errno));

			CStr Resolved = pResolved;
			free(pResolved);

			return Resolved;
#endif
		}
	}

	// Empty ownership names preserve the corresponding owner or group. If a child application's directory is a link, change the link itself.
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

		CStr Directory = fg_ResolveApplicationDirectory(_LinkDirectory);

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

			// Continue up the path to include real parents even if a descendant is linked.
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

#ifdef DPlatformFamily_Windows
			// The owner of a link can change where it points, so links below the application directory keep their owner.
			if (CFileBeneath::fs_GetType(Directory, Path) == EFileBeneathType::mc_Other)
				continue;
#endif
			CFileBeneath::fs_SetOwnerAndGroup(Directory, Path, _User, _Group);
		}
	}

	// Returns the owner of a directory if that account could redirect files the AppManager uses there, and an empty string if it is the account of
	// the AppManager or one that controls the system anyway. Follows links, as an application account gets the target of a linked directory.
	NStr::CStr fg_AppManager_UntrustedDirectoryOwner(NStr::CStr const &_Directory)
	{
		using namespace NMib::NStr;

#ifdef DPlatformFamily_Windows
		HANDLE pDirectory = CreateFileW
			(
				NMib::NFile::NPlatform::fg_ConvertToWindowsPathLocal(_Directory)
				, READ_CONTROL
				, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
				, nullptr
				, OPEN_EXISTING
				, FILE_FLAG_BACKUP_SEMANTICS
				, nullptr
			)
		;
		HANDLE pToken = nullptr;
		PSECURITY_DESCRIPTOR pDescriptor = nullptr;
		DWORD Error = pDirectory == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
		auto Cleanup = g_OnScopeExit / [&]
			{
				if (pDescriptor)
					LocalFree(pDescriptor);
				if (pToken)
					CloseHandle(pToken);
				if (pDirectory != INVALID_HANDLE_VALUE)
					CloseHandle(pDirectory);
			}
		;

		PSID pOwner = nullptr;
		if (!Error)
			Error = GetSecurityInfo(pDirectory, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &pOwner, nullptr, nullptr, nullptr, &pDescriptor);

		alignas(TOKEN_USER) uint8 User[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
		DWORD nUserBytes = 0;
		if (!Error && (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &pToken) || !GetTokenInformation(pToken, TokenUser, User, sizeof(User), &nUserBytes)))
			Error = GetLastError();

		if (Error)
			DMibError("Could not check the owner of the directory '{}': {}"_f << _Directory << NMib::NPlatform::fg_Win32_GetLastErrorStr(Error));

		if
		(
			pOwner
			&& (EqualSid(pOwner, reinterpret_cast<TOKEN_USER const *>(User)->User.Sid) || IsWellKnownSid(pOwner, WinLocalSystemSid) || IsWellKnownSid(pOwner, WinBuiltinAdministratorsSid))
		)
		{
			return {};
		}

		CStr Owner = NMib::NFile::CFile::fs_GetOwner(_Directory);

		return Owner.f_IsEmpty() ? CStr("unknown account") : Owner;
#else
		CStr Owner = NMib::NFile::CFile::fs_GetOwner(_Directory);
		if (Owner == NSys::fg_UserManagement_GetProcessEffectiveUserName() || Owner == "root")
			return {};

		return Owner;
#endif
	}

	namespace
	{
		// Returns zero if the path is not a regular file.
		umint fg_GetHardLinks(NStr::CStr const &_Path)
		{
			using namespace NMib::NStr;

#ifdef DPlatformFamily_Windows
			HANDLE pFile = CreateFileW
				(
					NMib::NFile::NPlatform::fg_ConvertToWindowsPathLocal(_Path)
					, FILE_READ_ATTRIBUTES
					, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
					, nullptr
					, OPEN_EXISTING
					, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS
					, nullptr
				)
			;
			BY_HANDLE_FILE_INFORMATION Information;
			bool bRead = pFile != INVALID_HANDLE_VALUE && GetFileInformationByHandle(pFile, &Information);
			DWORD Error = bRead ? ERROR_SUCCESS : GetLastError();
			if (pFile != INVALID_HANDLE_VALUE)
				CloseHandle(pFile);

			if (!bRead)
				DMibError("Could not read the number of hard links of application file '{}': {}"_f << _Path << NMib::NPlatform::fg_Win32_GetLastErrorStr(Error));

			return (Information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ? 0 : Information.nNumberOfLinks;
#else
			struct stat Stat;
			if (::lstat(_Path.f_GetStr(), &Stat) != 0)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("lstat('{}') when checking the owner of an application file") << _Path, errno));

			return S_ISREG(Stat.st_mode) ? Stat.st_nlink : 0;
#endif
		}
	}

	// Skip files whose ownership already matches or whose other hard links can lie outside the application. On Linux, an ownership change
	// can clear capabilities.
	bool fg_AppManager_ApplicationFileNeedsOwners(NStr::CStr const &_Path, NStr::CStr const &_User, NStr::CStr const &_Group)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		umint nHardLinks = fg_GetHardLinks(_Path);
		if (!nHardLinks)
			return false;

		bool bChangeUser = !_User.f_IsEmpty() && CFile::fs_GetOwnerOnLink(_Path) != _User;
		bool bChangeGroup = !_Group.f_IsEmpty() && CFile::fs_GetGroupOnLink(_Path) != _Group;
		if (!bChangeUser && !bChangeGroup)
			return false;

		if (nHardLinks > 1)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Keeping ownership of application file '{}' because it has multiple hard links", _Path);
			return false;
		}

		return true;
	}

	// Return an empty path if the executable is missing or if it or a directory component below the supplied root is a link at lookup time.
	NStr::CStr fg_AppManager_LowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		CStr Path = _Directory / _Executable;
		if (fg_AppManager_HasLinkedParent(_Directory, _Executable) || CFile::fs_FileExists(Path, EFileAttrib_Link))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Skipping capabilities for low-port executable '{}' because it or a parent directory is a link", Path);
			return {};
		}

		if (!CFile::fs_FileExists(Path, EFileAttrib_File))
			return {};

		return Path;
	}

	namespace
	{
		void fg_CheckReplacementAborted(NAtomic::TCAtomic<bool> const *_pAbort)
		{
			if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
				DMibError("The replacement of the application files was aborted");
		}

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

		auto fg_FindFilesToInstall(NStr::CStr const &_Directory, NStr::CStr const &_SourceDirectory, NContainer::TCVector<NStr::CStr> const &_Files, NAtomic::TCAtomic<bool> const *_pAbort)
			-> NContainer::TCVector<NStr::CStr>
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
				fg_CheckReplacementAborted(_pAbort);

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
				, NAtomic::TCAtomic<bool> const *_pAbort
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
						fg_CheckReplacementAborted(_pAbort);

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
				fg_CheckReplacementAborted(_pAbort);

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
					FindOptions.m_fCheckAbort = [_pAbort]
						{
							fg_CheckReplacementAborted(_pAbort);
						}
					;

					for (auto &Found : CFile::fs_FindFiles(FindOptions))
					{
						fg_CheckReplacementAborted(_pAbort);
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
		}
	}

	// Cancellation can leave a partial replacement. Old-file cleanup skips .home and .tmp, but a compatible staged entry can still
	// replace a private file.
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
				fg_CheckReplacementAborted(_pAbort);
			}
		;

		NContainer::TCVector<CStr> OldFiles;
		for (auto &File : _OldFiles)
		{
			if (!fg_AppManager_IsInPrivateDirectory(File))
				OldFiles.f_Insert(File);
		}

		NContainer::TCVector<CStr> Files;
		for (auto &File : fg_FindFilesToInstall(_Directory, _SourceDirectory, _Files, _pAbort))
		{
			if (fg_AppManager_IsInPrivateDirectory(File))
			{
				fCheckAbort();

				if (fg_PrivateEntryInTheWay(_Directory, _SourceDirectory, File))
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Skipping package entry '{}' because it conflicts with an existing application entry", File);
					continue;
				}
			}

			Files.f_Insert(File);
		}

		fg_CheckFileConflicts(_Directory, _SourceDirectory, OldFiles, Files, _pAbort);

		NContainer::TCSet<CStr> NewDirectories;
		for (auto &File : Files)
		{
			fCheckAbort();

			CStr SourcePath = _SourceDirectory / File;
			if (!CFile::fs_FileExists(SourcePath, EFileAttrib_File | EFileAttrib_Link) && CFile::fs_FileExists(SourcePath, EFileAttrib_Directory))
				NewDirectories[File];
		}

		for (auto &File : OldFiles)
		{
			fCheckAbort();

			if (NewDirectories.f_FindEqual(File) && fg_IsRealDirectory(_Directory, File))
				continue;

			fg_AppManager_DeleteApplicationFile(_Directory, File);
		}

#ifndef DPlatformFamily_Windows
		NContainer::TCSet<CStr> KeptDirectories;
		for (auto &File : Files)
		{
			fCheckAbort();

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
			fCheckAbort();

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
