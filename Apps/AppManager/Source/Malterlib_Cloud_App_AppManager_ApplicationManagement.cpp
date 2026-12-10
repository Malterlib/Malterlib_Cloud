// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Cryptography/RandomID>
#include <Mib/File/FileBeneath>
#include "Malterlib_Cloud_App_AppManager.h"

#ifdef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/WindowsFilePath>
#endif

namespace NMib::NCloud::NAppManager
{
	CStr CAppManagerActor::fp_GetApplicationStopErrors(TCAsyncResult<uint32> const &_Result, CStr const &_Name)
	{
		if (!_Result)
			return fg_Format("Error stopping application '{}'{\n}", _Result.f_GetExceptionStr());
		else if (*_Result)
			return fg_Format("Application '{}' exited with non 0 status: {}{\n}", _Name, *_Result);
		return {};
	}

	static constexpr EFileAttrib gc_RootAttributes
		= EFileAttrib_UnixAttributesValid
		| EFileAttrib_UserRead
		| EFileAttrib_UserWrite
		| EFileAttrib_UserExecute
		| EFileAttrib_GroupRead
		| EFileAttrib_GroupExecute
		| EFileAttrib_EveryoneRead
		| EFileAttrib_EveryoneExecute
	;

	void CAppManagerActor::fsp_UpdateAttributes(CStr const &_File)
	{
		auto CurrentAttributes = CFile::fs_GetAttributes(_File);
		CFile::fs_SetAttributes
			(
				_File
				, EFileAttrib_UnixAttributesValid
				| (CurrentAttributes & EFileAttrib_UserRead)
				| (CurrentAttributes & EFileAttrib_UserWrite)
				| (CurrentAttributes & EFileAttrib_UserExecute)
				| (CurrentAttributes & EFileAttrib_GroupRead)
				| (CurrentAttributes & EFileAttrib_GroupExecute)
				| (CurrentAttributes & EFileAttrib_EveryoneRead)
				| (CurrentAttributes & EFileAttrib_EveryoneExecute)
			)
		;
	}

	// Returns the archive of a package, or empty when the package is a directory. A directory that holds nothing but an archive is that archive,
	// as the download of a package from a version manager is. Blocks on the file system.
	CStr CAppManagerActor::fsp_FindPackageArchive(CStr const &_Source)
	{
		if (!CFile::fs_FileExists(_Source, EFileAttrib_Directory))
			return _Source;

		auto Files = CFile::fs_FindFiles(_Source + "/*");
		if (Files.f_GetLen() != 1 || !(Files[0].f_EndsWith(".tar.gz") || Files[0].f_EndsWith(".tar.zst") || Files[0].f_EndsWith(".tar")))
			return {};

		return Files[0];
	}

	// Returns the directory that holds the files of the package for fsp_UnpackApplication: the package itself when it is a directory, or empty
	// when it is an archive, which is extracted into _ArchiveDestination.
	//
	// Extracting a large archive takes long, so the extraction runs as a launch that shutdown ends with its process tree instead of waiting for it,
	// and that it refuses once it began. _ArchiveDestination then holds part of the package, which the caller deletes.
	TCFuture<CStr> CAppManagerActor::fp_PreparePackageSource(CStr _Source, CStr _ArchiveDestination, CStr _ApplicationName, TCFunction<void (CStr const &_Info)> _fOnInfo)
	{
		CStr Archive;
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			Archive = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_Source, _ArchiveDestination]() -> CStr
					{
						CStr Archive = fsp_FindPackageArchive(_Source);
						if (!Archive.f_IsEmpty())
							CFile::fs_CreateDirectory(_ArchiveDestination);

						return Archive;
					}
				)
			;
		}

		if (Archive.f_IsEmpty())
			co_return _Source;

		CProcessLaunchActor::CSimpleLaunch Launch
			(
				mp_State.m_RootDirectory / "bin/bsdtar"
				, fg_CreateVector<CStr>("--no-same-owner", "--no-xattr", "-xf", Archive)
				, _ArchiveDestination
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			)
		;
		Launch.m_Params.m_bMergeEnvironment = true;
		Launch.m_LogName = "Application/{}/Extract"_f << _ApplicationName;

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "[{}] Extracting application", _ApplicationName);

		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(Launch)).f_Wrap();
		if (!Result)
			co_return DMibErrorInstance("[{}] Extracting application failed: {}"_f << _ApplicationName << Result.f_GetExceptionStr());

		if (CStr Output = Result->f_GetCombinedOut().f_Trim(); !Output.f_IsEmpty())
			_fOnInfo(Output);

		co_return {};
	}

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

	// Gives the owner full access to the directories inside _Directory, which moving and deleting their entries needs. Links aren't followed, so
	// nothing outside _Directory changes. Setting *_pAbort ends the pass with the error of an aborted unpack before
	// its next directory.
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

	// An empty _Source means that _Destination already holds the package, which fp_PreparePackageSource extracted there. Archives are extracted
	// by fp_PreparePackageSource, so _Source is otherwise a directory. With _bMoveSourceFiles, _Source is an extracted archive on the file system
	// of _Destination, whose files are moved into place instead of copied: they keep the modes and hard links of the package from when they
	// appear, and large files aren't read into memory. Setting *_pAbort ends the check of a forced install, the copy and the ownership changes
	// with an error before their next entry.
	auto CAppManagerActor::fsp_UnpackApplication
		(
			CStr const &_Source
			, CStr const &_Destination
			, CApplicationSettings const &_Settings
			, TCVector<CStr> &o_Files
			, TCSet<CStr> const &_AllowExist
			, bool _bForceInstall
			, bool _bMoveSourceFiles
			, bool _bEnvironmentManagedStorage
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			, NAtomic::TCAtomic<bool> const *_pAbort
		)
		-> void
	{
		auto fCheckAbort = [&]
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The unpacking of the application was aborted");
			}
		;

		if (!_Source.f_IsEmpty() && !CFile::fs_FileExists(_Source, EFileAttrib_Directory))
			DMibError("The package '{}' isn't a directory, so it has to be extracted first"_f << _Source);

#ifndef DPlatformFamily_Windows
		// Moving a file out of an extracted directory needs write access to that directory, as does deleting the extraction after a refusal
		// below, and the package can leave it out. The installed directories get the owner access from gc_OwnerAccess anyway, so adding it to
		// the extracted directories doesn't change what is installed.
		if (_bMoveSourceFiles && !_Source.f_IsEmpty())
			fsp_GiveOwnerAccessToDirectories(_Source, _pAbort);
#endif

		// The allowed paths are matched by whole path components, so a package file such as .Environment.toml isn't taken for the .Environment
		// directory.
		auto fIsAllowedToExist = [&](CStr const &_Path)
			{
				for (auto &Allow : _AllowExist)
				{
					if (_Path == Allow || _Path.f_StartsWith(Allow + "/"))
						return true;
				}

				return false;
			}
		;

		if (!_bForceInstall && !_Source.f_IsEmpty() && CFile::fs_FileExists(_Destination))
		{
			auto FoundFiles = CFile::fs_FindFiles(_Destination + "/*");
			for (auto &File : FoundFiles)
			{
				if (!_AllowExist.f_FindEqual(File))
					DMibError(fg_Format("Application already exists at: '{}'. You have to manually delete it to resue the name", _Destination));
			}
		}
		auto fDirectoryReplacementError = [&](CStr const &_Path) -> CStr
			{
				if (!CFile::fs_FileExists(_Path, EFileAttrib_Directory) || CFile::fs_FileExists(_Path, EFileAttrib_Link))
					return {};

				CFile::CFindFilesOptions Options(_Path + "/*", false);
				Options.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
				Options.m_fCheckAbort = fCheckAbort;

				if (CFile::fs_FindFiles(Options).f_IsEmpty())
					return {};

				return "The package has a file or link at '{}', where a directory with files exists. Move the directory away to install the package."_f << _Path;
			}
		;

		// The parents of a package entry are directories in the package, so the copy replaces a link of the destination among them before it
		// copies the entry, and what the link points to stays as it is
		auto fIsBelowLink = [&](CStr const &_DestinationPath)
			{
				for (CStr Parent = CFile::fs_GetPath(_DestinationPath); Parent.f_GetLen() > _Destination.f_GetLen(); Parent = CFile::fs_GetPath(Parent))
				{
					if (CFile::fs_FileExists(Parent, EFileAttrib_Link))
						return true;
				}

				return false;
			}
		;

		// An extracted archive installs the entries under the allowed paths that the destination doesn't have, and the copy creates the parents
		// of an entry and reads its files before it reports it, so the entries whose destination the install keeps under the allowed paths are
		// removed from the extraction with what is below them first, before anything changes the destination: a file or a link, also one that
		// takes the place of a directory of the package, and a directory where the package has a file or link. Nothing is then written through a
		// kept link or below a kept file, and a kept file isn't read. Only directories on both sides stay, so their missing entries are installed.
		if (_bMoveSourceFiles && !_Source.f_IsEmpty() && CFile::fs_FileExists(_Destination, EFileAttrib_Directory))
		{
			// Deleting needs write access only to the parent directory, which the extracted directories have from above. Making a read-only
			// entry writable would change the mode of what a link of the package points to, like a file that the package installs elsewhere.
			// Windows refuses to delete read-only files, and sets the attributes of a link on the link itself.
			auto fDeleteEntry = [&](CFile::CFoundFile const &_Entry)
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
			;

			// A staged tree can be large, so it is deleted an entry at a time with the abort checks of the scans. The search reports a directory
			// after what is below it and doesn't follow links.
			auto fDeleteTree = [&](CFile::CFoundFile const &_Root)
				{
					CFile::CFindFilesOptions Options(_Root.m_Path + "/*", true);
					Options.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link | EFileAttrib_FindDirectoryLast;
					Options.m_fCheckAbort = fCheckAbort;

					for (auto &Entry : CFile::fs_FindFiles(Options))
					{
						fCheckAbort();
						fDeleteEntry(Entry);
					}

					fDeleteEntry(_Root);
				}
			;

			CFile::CFindFilesOptions SourceOptions(_Source + "/*", true);
			SourceOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
			SourceOptions.m_fCheckAbort = fCheckAbort;

			umint SourcePrefixLen = _Source.f_GetLen() + 1;
			for (auto &Found : CFile::fs_FindFiles(SourceOptions))
			{
				fCheckAbort();

				// An entry below a removed one is gone with it
				if (!CFile::fs_FileExists(Found.m_Path) && !CFile::fs_FileExists(Found.m_Path, EFileAttrib_Link))
					continue;

				CStr DestinationPath = _Destination / Found.m_Path.f_Extract(SourcePrefixLen);
				if (!fIsAllowedToExist(DestinationPath))
					continue;

				bool bDestinationLink = CFile::fs_FileExists(DestinationPath, EFileAttrib_Link);
				if (!bDestinationLink && !CFile::fs_FileExists(DestinationPath))
					continue;

				bool bSourceDirectory = (Found.m_Attribs & EFileAttrib_Directory) && !(Found.m_Attribs & EFileAttrib_Link);
				if (bSourceDirectory && !bDestinationLink && CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory))
					continue;

				if (bSourceDirectory)
					fDeleteTree(Found);
				else
					fDeleteEntry(Found);
			}
		}

		// A forced install refuses a package that replaces a directory with files before it changes anything, so the refusal leaves the
		// destination as it was.
		if (_bForceInstall && !_Source.f_IsEmpty() && CFile::fs_FileExists(_Destination, EFileAttrib_Directory))
		{
			CFile::CFindFilesOptions SourceOptions(_Source + "/*", true);
			SourceOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link;
			SourceOptions.m_fCheckAbort = fCheckAbort;

			umint SourcePrefixLen = _Source.f_GetLen() + 1;
			for (auto &Found : CFile::fs_FindFiles(SourceOptions))
			{
				fCheckAbort();

				if ((Found.m_Attribs & EFileAttrib_Directory) && !(Found.m_Attribs & EFileAttrib_Link))
					continue;

				CStr DestinationPath = _Destination / Found.m_Path.f_Extract(SourcePrefixLen);
				if (fIsAllowedToExist(DestinationPath))
					continue;

				if (fIsBelowLink(DestinationPath))
					continue;

				if (CStr Error = fDirectoryReplacementError(DestinationPath); !Error.f_IsEmpty())
					DMibError(Error);
			}

#ifndef DPlatformFamily_Windows
			// A directory that the destination keeps gets the mode of the package before files are moved or copied into it, as a created one,
			// so a private directory of the package stays private. The owner keeps access while the copy fills it, and the ownership pass below
			// removes write access for others.
			for (auto &Found : CFile::fs_FindFiles(SourceOptions))
			{
				fCheckAbort();

				if (!(Found.m_Attribs & EFileAttrib_Directory) || (Found.m_Attribs & EFileAttrib_Link))
					continue;

				CStr DestinationPath = _Destination / Found.m_Path.f_Extract(SourcePrefixLen);
				if (fIsAllowedToExist(DestinationPath) || fIsBelowLink(DestinationPath))
					continue;

				if (!CFile::fs_FileExists(DestinationPath, EFileAttrib_Directory) || CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
					continue;

				CFile::fs_SetAttributes(DestinationPath, EFileAttrib_UnixAttributesValid | gc_OwnerAccess | (CFile::fs_GetAttributes(Found.m_Path) & gc_PackagePermissions));
			}
#endif

			// The files of the package that replace files of the destination are moved before the copy, which would otherwise compare their
			// bytes in memory. The copy then finds them only in the destination, which a forced install keeps.
			if (_bMoveSourceFiles)
			{
				for (auto &Found : CFile::fs_FindFiles(SourceOptions))
				{
					fCheckAbort();

					if (!(Found.m_Attribs & EFileAttrib_File) || (Found.m_Attribs & EFileAttrib_Link))
						continue;

					CStr DestinationPath = _Destination / Found.m_Path.f_Extract(SourcePrefixLen);
					if (fIsAllowedToExist(DestinationPath) || fIsBelowLink(DestinationPath))
						continue;

					if (!CFile::fs_FileExists(DestinationPath, EFileAttrib_File) || CFile::fs_FileExists(DestinationPath, EFileAttrib_Link))
						continue;

					CFile::fs_AtomicReplaceFile(Found.m_Path, DestinationPath);
				}
			}
		}

#ifndef DPlatformFamily_Windows
		TCMap<CStr, CStr> CopiedFiles;
#endif

		// The copy of a directory package holds a file in memory to compare or copy it. Large packages come as archives, whose files are moved.
		// The copy reads each file before it reports it, also one it moves, so the files of a package must be readable by the AppManager.
		if (!_Source.f_IsEmpty())
		{
			CFile::fs_DiffCopyFileOrDirectory
				(
					_Source
					, _Destination
					, [&](CFile::EDiffCopyChange _Change, NStr::CStr const &_Source, NStr::CStr const &_Destination, NStr::CStr const &_Link) -> CFile::EDiffCopyChangeAction
					{
						fCheckAbort();

						// A forced install keeps the files that only the destination has. Deletions with a source replace a destination entry of
						// another type, or a link with another target, with the entry of the package.
						if
						(
							_bForceInstall
							&& _Source.f_IsEmpty()
							&& (_Change == CFile::EDiffCopyChange_DirectoryDeleted || _Change == CFile::EDiffCopyChange_FileDeleted || _Change == CFile::EDiffCopyChange_LinkDeleted)
						)
						{
							return CFile::EDiffCopyChangeAction_Skip;
						}

						// An extracted archive installs the entries under the allowed paths that the destination doesn't have, like the seed files of
						// .home, as an extraction into place did. What the destination has there stays, and the allowed paths stay out of the
						// package files.
						if (fIsAllowedToExist(_Destination))
						{
							bool bCreated
								= _Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_DirectoryCreated || _Change == CFile::EDiffCopyChange_LinkCreated
							;

							if (!_bMoveSourceFiles || !bCreated || CFile::fs_FileExists(_Destination) || CFile::fs_FileExists(_Destination, EFileAttrib_Link))
								return CFile::EDiffCopyChangeAction_Skip;
						}

						if (_bMoveSourceFiles && (_Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_FileChanged))
						{
							CFile::fs_AtomicReplaceFile(_Source, _Destination);
							return CFile::EDiffCopyChangeAction_Skip;
						}

#ifndef DPlatformFamily_Windows
						// A file that a forced install finds with the bytes of the package keeps its attributes, so it gets the mode of the package, and
						// a private file of the package stays private. The ownership pass below removes write access for others.
						if (_Change == CFile::EDiffCopyChange_NoChange)
						{
							CFile::fs_SetAttributes(_Destination, EFileAttrib_UnixAttributesValid | (CFile::fs_GetAttributes(_Source) & gc_PackagePermissions));
							return CFile::EDiffCopyChangeAction_Perform;
						}

						// The copy writes a file with default permissions, so it gets the mode of the package after the copy
						if (_Change == CFile::EDiffCopyChange_FileCreated || _Change == CFile::EDiffCopyChange_FileChanged)
							CopiedFiles[_Destination] = _Source;

						// A directory gets the mode of the package, so a private directory of the package stays private. The owner keeps access
						// while the copy fills it, and the ownership pass below removes write access for others. Package permissions are the mode bits,
						// so ACLs that an archive restored on its directories aren't installed, as for directory packages.
						if (_Change == CFile::EDiffCopyChange_DirectoryCreated)
						{
							CFile::fs_CreateDirectory
								(
									_Destination
									, EFileAttrib_UnixAttributesValid | gc_OwnerAccess | (CFile::fs_GetAttributes(_Source) & gc_PackagePermissions)
									, EFileAttrib_UnixAttributesValid | gc_OwnerAccess
								)
							;

							return CFile::EDiffCopyChangeAction_Skip;
						}
#endif

						// Replacing a directory with a file or link of the package deletes it recursively, so only an empty directory is replaced. A
						// directory with files, which a forced install can find kept from a removed application, fails the install instead.
						if (_Change == CFile::EDiffCopyChange_DirectoryDeleted)
						{
							if (CStr Error = fDirectoryReplacementError(_Destination); !Error.f_IsEmpty())
								DMibError(Error);
						}

						return CFile::EDiffCopyChangeAction_Perform;
					}
					, {}
					, 0.0
				)
			;
		}

#ifndef DPlatformFamily_Windows
		for (auto &Source : CopiedFiles)
		{
			fCheckAbort();
			CFile::fs_SetAttributes(CopiedFiles.fs_GetKey(Source), EFileAttrib_UnixAttributesValid | (CFile::fs_GetAttributes(Source) & gc_PackagePermissions));
		}
#endif

		auto &Settings = _Settings;

		if (!Settings.m_Executable.f_IsEmpty())
		{
			CStr ExcutableFile = fg_Format("{}/{}", _Destination, Settings.m_Executable);

			// An executable link in environment-managed storage can target a file available only in the guest. The agent checks it at launch. In
			// host storage the install check requires EFileAttrib_File on Windows or EFileAttrib_Executable on POSIX.
			bool bLink = _bEnvironmentManagedStorage && CFile::fs_FileExists(ExcutableFile, EFileAttrib_Link) && (CFile::fs_GetAttributesOnLink(ExcutableFile) & EFileAttrib_Link);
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

		CFile::CFindFilesOptions FindOptions(_Destination + "/*", true);
		FindOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link | EFileAttrib_FindDirectoryLast;
		FindOptions.m_fCheckAbort = fCheckAbort;

		auto Files = CFile::fs_FindFiles(FindOptions);

		CFile::fs_SetAttributes(_Destination, gc_RootAttributes);

		// The package files are the files of the destination outside the allowed paths, so a forced install also lists the files it keeps from a
		// removed application there, which the next update removes as package files. Applications keep the data that outlives updates in their
		// home directory, .home, which is an allowed path.
		umint PrefixLen = _Destination.f_GetLen() + 1;
		for (auto &File : Files)
		{
			fCheckAbort();

			if (fIsAllowedToExist(File.m_Path))
				continue;

			// Ownership and mode changes follow links. A package for another platform can contain targets available only on that platform.
			if (File.m_Attribs & EFileAttrib_Link)
			{
				o_Files.f_Insert(File.m_Path.f_Extract(PrefixLen));
				continue;
			}

			if (!Settings.m_RunAsUser.f_IsEmpty())
				CFile::fs_SetOwner(File.m_Path, _pUniqueUserGroup->f_GetUser(Settings.m_RunAsUser));
			if (!Settings.m_RunAsGroup.f_IsEmpty())
				CFile::fs_SetGroup(File.m_Path, _pUniqueUserGroup->f_GetGroup(Settings.m_RunAsGroup));

			fsp_UpdateAttributes(File.m_Path);

			o_Files.f_Insert(File.m_Path.f_Extract(PrefixLen));
		}
	}

	TCFuture<void> CAppManagerActor::fp_UpdateApplicationJson(TCSharedPointer<CApplication> _pApplication)
	{
		auto &Application = *_pApplication;
		if (Application.m_bDeleted)
			co_return DMibErrorInstance("Application has been deleted");

		if (Application.m_bEphemeral)
			co_return {};

		auto &Settings = Application.m_Settings;

		auto &ApplicationJson = mp_State.m_StateDatabase.m_Data["Applications"][Application.m_Name];
		ApplicationJson["Executable"] = Settings.m_Executable;
		ApplicationJson["RunAsUser"] = Settings.m_RunAsUser;
		ApplicationJson["RunAsGroup"] = Settings.m_RunAsGroup;
		ApplicationJson["RunAsUserHasShell"] = Settings.m_bRunAsUserHasShell;
		ApplicationJson["DistributedApp"] = Settings.m_bDistributedApp;
		{
			auto &Parameters = ApplicationJson["Parameters"].f_Array();
			Parameters.f_Clear();
			for (auto &Parameter : Settings.m_ExecutableParameters)
				Parameters.f_Insert(Parameter);
		}
		ApplicationJson["EncryptionStorage"] = Settings.m_EncryptionStorage;
		ApplicationJson["EncryptionFileSystem"] = Settings.m_EncryptionFileSystem;
		ApplicationJson["ParentApplication"] = Settings.m_ParentApplication;
		ApplicationJson["VersionManagerApplication"] = Settings.m_VersionManagerApplication;
		ApplicationJson["LastInstalledVersion"] = Application.m_LastInstalledVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionInfo"] = Application.m_LastInstalledVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionFinished"] = Application.m_LastInstalledVersionFinished.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastInstalledVersionInfoFinished"] = Application.m_LastInstalledVersionInfoFinished.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastMigratedVersion"] = Application.m_LastMigratedVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastMigratedVersionInfo"] = Application.m_LastMigratedVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersion"] = Application.m_LastTriedInstalledVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersionInfo"] = Application.m_LastTriedInstalledVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["LastTriedInstalledVersionError"] = Application.m_LastTriedInstalledVersionError;
		{
			auto &ToGrant = ApplicationJson["LowPortExecutablesToGrant"] = CEJsonSortedYaml();
			ToGrant.f_Object();
			for (auto &Digest : Application.m_LowPortExecutablesToGrant)
				ToGrant[Application.m_LowPortExecutablesToGrant.fs_GetKey(Digest)] = Digest;
		}

		ApplicationJson["WantVersion"] = Application.m_WantVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["WantVersionInfo"] = Application.m_WantVersionInfo.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["NewestUnconditionalVersion"] = Application.m_NewestUnconditionalVersion.f_ToJson<CEJsonSortedYaml>();
		ApplicationJson["NewestUnconditionalVersionInfo"] = Application.m_NewestUnconditionalVersionInfo.f_ToJson<CEJsonSortedYaml>();

		ApplicationJson["LastFailedInstalledVersionFailureStage"] = (uint32)Application.m_LastFailedInstalledVersionFailureStage;
		ApplicationJson["AutoUpdate"] = Settings.m_bAutoUpdate;

		{
			ApplicationJson.f_RemoveMember("AutoUpdateTags");
			auto &Array = ApplicationJson["UpdateTags"].f_Array();
			Array.f_Clear();
			for (auto &Tag : Settings.m_UpdateTags)
				Array.f_Insert(Tag);
		}
		{
			ApplicationJson.f_RemoveMember("AutoUpdateBranches");
			auto &Array = ApplicationJson["UpdateBranches"].f_Array();
			Array.f_Clear();
			for (auto &Branch : Settings.m_UpdateBranches)
				Array.f_Insert(Branch);
		}
		{
			auto &UpdateScripts = ApplicationJson["UpdateScripts"] = CEJsonSortedYaml();
			UpdateScripts.f_Object();
			UpdateScripts["PreUpdate"] = Settings.m_UpdateScripts.m_PreUpdate;
			UpdateScripts["PostUpdate"] = Settings.m_UpdateScripts.m_PostUpdate;
			UpdateScripts["PostLaunch"] = Settings.m_UpdateScripts.m_PostLaunch;
			UpdateScripts["OnError"] = Settings.m_UpdateScripts.m_OnError;
		}

		ApplicationJson["SelfUpdateSource"] = Settings.m_bSelfUpdateSource;
		ApplicationJson["Files"] = Application.m_Files;

		ApplicationJson["AssociatedHostID"] = Application.m_AssociatedHostID;
		ApplicationJson["UpdateGroup"] = Settings.m_UpdateGroup;
#ifdef DPlatformFamily_Windows
		ApplicationJson["RunAsUserPassword"] = Settings.m_RunAsUserPassword;
#endif

		{
			auto &Json = ApplicationJson["OSDependencies"] = CEJsonSortedYaml();
			Json.f_Object();
			for (auto &Packages : Settings.m_OSDependencies)
			{
				auto &PackagesJson = Json[Settings.m_OSDependencies.fs_GetKey(Packages)];
				PackagesJson.f_Array().f_Clear();
				for (auto &Package : Packages)
					PackagesJson.f_Insert(Package);
			}
		}

		{
			auto &BackupJson = ApplicationJson["Backup"] = CEJsonSortedYaml();
			BackupJson.f_Object();
			{
				auto &Json = BackupJson["IncludeWildcards"] = CEJsonSortedYaml();
				Json.f_Object();
				for (auto &Destination : Settings.m_Backup_IncludeWildcards)
				{
					auto &DestinationJson = Json[Settings.m_Backup_IncludeWildcards.fs_GetKey(Destination)];

					if (Destination)
						DestinationJson = *Destination;
					else
						DestinationJson = nullptr;
				}
			}
			{
				auto &Json = BackupJson["ExcludeWildcards"];
				Json.f_Array().f_Clear();
				for (auto &Wildcard : Settings.m_Backup_ExcludeWildcards)
					Json.f_Insert(Wildcard);
			}
			{
				auto &Json = BackupJson["AddSyncFlagsWildcards"] = CEJsonSortedYaml();
				Json.f_Object();
				for (auto &Flags : Settings.m_Backup_AddSyncFlagsWildcards)
					Json[Settings.m_Backup_AddSyncFlagsWildcards.fs_GetKey(Flags)] = CEJsonSortedYaml::fs_FromCompatible(CDirectoryManifestFile::fs_GenerateSyncFlags(Flags));
			}
			{
				auto &Json = BackupJson["RemoveSyncFlagsWildcards"] = CEJsonSortedYaml();
				Json.f_Object();
				for (auto &Flags : Settings.m_Backup_RemoveSyncFlagsWildcards)
					Json[Settings.m_Backup_RemoveSyncFlagsWildcards.fs_GetKey(Flags)] = CEJsonSortedYaml::fs_FromCompatible(CDirectoryManifestFile::fs_GenerateSyncFlags(Flags));
			}
			BackupJson["NewBackupIntervalHours"] = CTimeSpanConvert(Settings.m_Backup_NewBackupInterval).f_GetHoursFloat();
			BackupJson["Enabled"] = Settings.m_bBackupEnabled;
		}

		{
			auto &RegisterInfo = ApplicationJson["RegisterInfo"] = CEJsonSortedYaml();
			RegisterInfo.f_Object();
			RegisterInfo["UpdateType"] = Application.m_RegisterInfo.m_UpdateType;

			if (Application.m_RegisterInfo.m_Resources_Files)
				RegisterInfo["ResourcesFiles"] = *Application.m_RegisterInfo.m_Resources_Files;

			if (Application.m_RegisterInfo.m_Resources_FilesPerProcess)
				RegisterInfo["ResourcesFilesPerProcess"] = *Application.m_RegisterInfo.m_Resources_FilesPerProcess;

			if (Application.m_RegisterInfo.m_Resources_Threads)
				RegisterInfo["ResourcesThreads"] = *Application.m_RegisterInfo.m_Resources_Threads;

			if (Application.m_RegisterInfo.m_Resources_Processes)
				RegisterInfo["ResourcesProcesses"] = *Application.m_RegisterInfo.m_Resources_Processes;

			if (Application.m_RegisterInfo.m_Resources_MaxMapCount)
				RegisterInfo["ResourcesMaxMapCount"] = *Application.m_RegisterInfo.m_Resources_MaxMapCount;
		}
		{
			auto &Array = ApplicationJson["Dependencies"].f_Array();
			Array.f_Clear();
			for (auto &Dependency : Settings.m_Dependencies)
				Array.f_Insert(Dependency);
		}
		ApplicationJson["StopOnDependencyFailure"] = Settings.m_bStopOnDependencyFailure;

		ApplicationJson["PreventLaunchUser"] = Application.m_bPreventLaunch_User;
		ApplicationJson["PreventLaunchUpdate"] = Application.m_bPreventLaunch_Update;
		ApplicationJson["SelfUpdatePending"] = Settings.m_bSelfUpdateSource && Application.m_bJustUpdated;
		ApplicationJson["AppManagerVersion"] = Settings.m_AppManagerVersion;
		ApplicationJson["LaunchInProcess"] = Settings.m_bLaunchInProcess;
		ApplicationJson["LaunchEnvironment"] = Settings.m_LaunchEnvironment;

		co_return co_await mp_State.m_StateDatabase.f_Save();
	}

	void CAppManagerActor::fsp_CreateApplicationUserGroup
		(
			CApplicationSettings const &_Settings
			, TCFunction<void (CStr const &_Info)> const &_fLogInfo
			, CStr const &_HomeDir
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
		)
	{
		CStr Group = _pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup);
		CStr User = _pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);

		if (!_Settings.m_RunAsGroup.f_IsEmpty())
		{
			CStr GroupID;
			if (!NSys::fg_UserManagement_GroupExists(Group, GroupID))
			{
				NSys::fg_UserManagement_CreateGroup(Group, GroupID);
				if (_fLogInfo)
					_fLogInfo(fg_Format("Created group '{}' with resulting group ID: {}", Group, GroupID));
			}
		}
		if (!_Settings.m_RunAsUser.f_IsEmpty())
		{
			CStr UserID;
			if (!NSys::fg_UserManagement_UserExists(User, UserID))
			{
				NSys::fg_UserManagement_CreateUser
					(
						Group
						, User
#ifdef DPlatformFamily_Windows
						, _Settings.m_RunAsUserPassword
#else
						, ""
#endif
						, User
						, _HomeDir
						, UserID
						, _Settings.m_bRunAsUserHasShell ? NSys::EUserManagementCreateUserFlag_ShellAccess : NSys::EUserManagementCreateUserFlag_None
					)
				;
				if (_fLogInfo)
					_fLogInfo(fg_Format("Created user '{}' with resulting user ID: {}", User, UserID));
			}
		}
	}

	// Returns the low port executables whose capabilities couldn't be set, with their digests, for a launch to grant once it has installed the OS
	// dependencies. _FilesVersionInfo is the version info of the files in _ApplicationDir, which names the low port executables.
	// _ReassignFileOwners selects with EApplicationSetting_RunAsUser and EApplicationSetting_RunAsGroup the parts of the account of _Settings
	// that the regular files and the package directories of _Files get, for entries that an install or update brings, a changed account or a
	// forced update of the permissions; otherwise those entries keep the owners an administrator can have given them. Setting *_pAbort ends the
	// pass over the files with an error.
	auto CAppManagerActor::fsp_UpdateApplicationFilePermissions
		(
			CStr const &_ApplicationDir
			, TCSharedPointer<CApplication> const &_pApplication
			, CApplicationSettings const &_Settings
			, CVersionManager::CVersionInformation const &_FilesVersionInfo
			, TCVector<CStr> const &_Files
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			, TCFunction<void (CStr const &_Info)> const &_fLogInfo
			, EApplicationSetting _ReassignFileOwners
			, NAtomic::TCAtomic<bool> const *_pAbort
		)
		-> TCMap<CStr, CStr>
	{
		TCMap<CStr, CStr> LowPortExecutablesToGrant;

		// Once the abort is set, shutdown can close the encrypted storage of a parent application, after which the paths resolve on the mount point,
		// so the pass creates nothing in the application directory after it
		if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
			DMibError("The update of the application file permissions was aborted");

#ifdef DPlatformFamily_Windows
		// Windows leaves ownership unchanged. All reparse points count as links there, including file-provider placeholders that do not redirect
		// the path.
		CFile::fs_CreateDirectory(_ApplicationDir + "/.home");
		CFile::fs_CreateDirectory(_ApplicationDir + "/.tmp");
#else
		CStr LinkDirectory = _Settings.m_ParentApplication.f_IsEmpty() ? _ApplicationDir : CFile::fs_GetPath(_ApplicationDir);

		// An administrator can link the home or temporary directory to other storage, so keep a link there but don't change owners through it. The
		// administrator who links them gives the run-as account access to the target, also after a run-as change. If a parent account linked the
		// child application's directory, only create missing directories there.
		bool bLinkedChild = LinkDirectory != _ApplicationDir && CFile::fs_FileExists(_ApplicationDir, EFileAttrib_Link);
		TCSet<CStr> Directories;
		for (auto pDirectory : {".home", ".tmp"})
		{
			if (CFile::fs_FileExists(_ApplicationDir / pDirectory, EFileAttrib_Link))
				continue;

			if (bLinkedChild)
				CFile::fs_CreateDirectory(_ApplicationDir / pDirectory);
			else
				fg_AppManager_CreateApplicationDirectory(_ApplicationDir, pDirectory);

			Directories[pDirectory];
		}

		CStr User = _pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);
		CStr Group = _pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup);
		CStr ReassignUser = (_ReassignFileOwners & EApplicationSetting_RunAsUser) != EApplicationSetting_None ? User : CStr();
		CStr ReassignGroup = (_ReassignFileOwners & EApplicationSetting_RunAsGroup) != EApplicationSetting_None ? Group : CStr();
		bool bReassign = !ReassignUser.f_IsEmpty() || !ReassignGroup.f_IsEmpty();

		TCSet<CStr> ReassignedEntries;
		for (auto &File : _Files)
		{
			if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
				DMibError("The update of the application file permissions was aborted");

			// Give new empty package directories and retained files the new account as needed. Unpacking can create directories as root and
			// retained files can still belong to the old account. A package directory that an update keeps gets the account too, so other
			// accounts get access through directories that the package doesn't list.
			if (CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_Link))
				Directories[CFile::fs_GetPath(File)];
			else if (CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_File))
			{
				Directories[CFile::fs_GetPath(File)];
				if (bReassign && fg_AppManager_ApplicationFileNeedsOwners(_ApplicationDir / File, ReassignUser, ReassignGroup))
					ReassignedEntries[File];
			}
			else if (bReassign && CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_Directory))
				ReassignedEntries[File];
		}

		fg_AppManager_SetApplicationDirectoryOwners(LinkDirectory, _ApplicationDir, Directories, User, Group, _pAbort);
		if (!ReassignedEntries.f_IsEmpty())
			fg_AppManager_SetApplicationDirectoryOwners(LinkDirectory, _ApplicationDir, ReassignedEntries, ReassignUser, ReassignGroup, _pAbort);
#endif

#ifdef DPlatformFamily_Linux
		// Changing the owner of an executable clears its capabilities. An AppManager restart before setcap below leaves the executable without
		// them until its permissions are updated again. Only declared low-port executables get capabilities back: capabilities set by hand on
		// package files are lost here, as they are when an update replaces the files.
		if (auto pLowPortExetutables = _FilesVersionInfo.m_ExtraInfo.f_GetMember("LowPortExecutables", EJsonType_Array))
		{
			// The pass stops before its next executable once shutdown aborts it. The setcap of one executable, and the digest of one that setcap
			// failed for, aren't interrupted: like a single file operation of a copy, they take seconds at most.
			for (auto &Executable : pLowPortExetutables->f_Array())
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The update of the application file permissions was aborted");

				if (!Executable.f_IsString())
					continue;

				// Look up the executable path inside the protected operation because filesystem lookup can fail as setcap can.
				CStr ExecutablePath = _ApplicationDir / Executable.f_String();
				try
				{
					ExecutablePath = fg_AppManager_LowPortExecutablePath(_ApplicationDir, Executable.f_String());
					if (ExecutablePath.f_IsEmpty())
						continue;

					CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});
					_fLogInfo("Setup low port executable support: setcap cap_net_bind_service=ep {}"_f << ExecutablePath);
				}
				catch (CException const &_Exception)
				{
					_fLogInfo("Failed to setup low port executable support running 'setcap cap_net_bind_service=ep {}': {}"_f << ExecutablePath << _Exception);

					// Dependencies installed at launch can supply setcap. Only read regular files because reading a FIFO with no writer would
					// block.
					try
					{
						if (CFileBeneath::fs_GetType(_ApplicationDir, Executable.f_String()) == EFileBeneathType::mc_File)
							LowPortExecutablesToGrant[Executable.f_String()] = fg_AppManager_LowPortExecutableDigest(ExecutablePath);
					}
					catch (CException const &_Exception)
					{
						_fLogInfo("Failed to read low port executable '{}', which its launch won't set the capabilities of: {}"_f << ExecutablePath << _Exception);
					}
				}
			}
		}
#endif

		CFile::fs_SetAttributes(_ApplicationDir, gc_RootAttributes);

		return LowPortExecutablesToGrant;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StopApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Stop, ApplicationName);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Start, ApplicationName);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RestartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Restart, ApplicationName);

		co_return 0;
	}

	// A launch that the dependencies of the application refused leaves it stopped. A start or restart command asked for it to run, so the
	// dependency handling launches it once they are satisfied, such as environment storage that opens later, as after an update. Other launch
	// failures mark it too; a start that fails because shutdown stopped the application while the start waited isn't a normal path.
	void CAppManagerActor::fp_LaunchWhenDependenciesSatisfied(TCSharedPointer<CApplication> const &_pApplication)
	{
		if (_pApplication->m_bStopped && !_pApplication->m_bDeleted && !_pApplication->f_IsLaunched())
			_pApplication->m_bAutoStart = true;
	}

	TCFuture<void> CAppManagerActor::fp_ClearPreventLaunch(TCSharedPointer<CApplication> _pApplication)
	{
		if (!_pApplication->m_bPreventLaunch_User && !_pApplication->m_bPreventLaunch_Update && !_pApplication->m_bPreventLaunch_DelayAfterFailure)
			co_return {};

		_pApplication->m_bPreventLaunch_User = false;
		_pApplication->m_bPreventLaunch_Update = false;
		_pApplication->m_bPreventLaunch_DelayAfterFailure = false;

		co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save application state");
		co_return {};
	}

	// Fails once shutdown started. Shutdown stops the applications once, so an application that starts after that pass would miss its pre-stop
	// and the close of its encryption. A shutdown that starts while the cleared launch blocks are saved gets them saved back, so the next
	// AppManager start doesn't launch an application that was stopped or blocked. Returns the blocks it cleared, which the caller restores with
	// fp_RestorePreventLaunch when shutdown ends the launch that follows.
	TCFuture<CAppManagerActor::CPreventLaunchFlags> CAppManagerActor::fp_ClearPreventLaunchUnlessStopping(TCSharedPointer<CApplication> _pApplication)
	{
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		CPreventLaunchFlags Previous;
		Previous.m_bUser = _pApplication->m_bPreventLaunch_User;
		Previous.m_bUpdate = _pApplication->m_bPreventLaunch_Update;
		Previous.m_bDelayAfterFailure = _pApplication->m_bPreventLaunch_DelayAfterFailure;

		co_await fp_ClearPreventLaunch(_pApplication);

		if (!mp_bStoppingApp && !mp_State.m_bStoppingApp)
			co_return fg_Move(Previous);

		co_await fp_RestorePreventLaunch(_pApplication, Previous);

		co_return DMibErrorInstance("The AppManager is shutting down");
	}

	TCFuture<void> CAppManagerActor::fp_RestorePreventLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous)
	{
		if (!_Previous.m_bUser && !_Previous.m_bUpdate && !_Previous.m_bDelayAfterFailure)
			co_return {};

		_pApplication->m_bPreventLaunch_User = _pApplication->m_bPreventLaunch_User || _Previous.m_bUser;
		_pApplication->m_bPreventLaunch_Update = _pApplication->m_bPreventLaunch_Update || _Previous.m_bUpdate;
		_pApplication->m_bPreventLaunch_DelayAfterFailure = _pApplication->m_bPreventLaunch_DelayAfterFailure || _Previous.m_bDelayAfterFailure;

		co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save application state");
		co_return {};
	}

	// A launch or application startup that a shutdown ended leaves the launch blocks as they were before the start or restart cleared them, so the
	// next AppManager start doesn't launch an application that was stopped or blocked. Doesn't fail: a failed save is logged.
	auto CAppManagerActor::fp_RestorePreventLaunchAfterShutdownEndedLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous, CDistributedAppAuditor _Auditor)
		-> TCFuture<void>
	{
		if (!mp_bStoppingApp && !mp_State.m_bStoppingApp)
			co_return {};

		auto Result = co_await fp_RestorePreventLaunch(_pApplication, _Previous).f_Wrap();
		if (!Result)
			_Auditor.f_Warning(fg_Format("Failed to restore the launch blocks of '{}': {}", _pApplication->m_Name, Result.f_GetExceptionStr()));

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Start(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationStart"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Start application", Permissions) % "Permission denied starting application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application start, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application start, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		if (!pApplication->m_ProcessLaunch.f_IsOfType<void>() || pApplication->m_bLaunched)
			co_return Auditor.f_Exception("Application already started");

		// Updates launch their new builds without this check.
		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		auto LaunchAppResult = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!LaunchAppResult)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			pThis->fp_LaunchWhenDependenciesSatisfied(pApplication);
			co_return Auditor.f_Exception(fg_Format("Failed to launch app. Might retry periodically. {}", LaunchAppResult.f_GetExceptionStr()));
		}

		if (LaunchAppResult->m_StartupError)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			co_return Auditor.f_Exception(fg_Format("Application startup failed: {}", LaunchAppResult->m_StartupError));
		}

		Auditor.f_Info(fg_Format("Started '{}'", _Name));

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Stop(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationStop"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Stop application", Permissions) % "Permission denied stopping application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application stop, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application stop, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		// A stopped application that waits to launch, after a settings change or a start that waits for its dependencies, is stopped so that it
		// doesn't launch. Its stop goes through its dependents like any stop, so in a dependency cycle it waits for itself, as stops of running
		// applications in a cycle do on master: the applications of a cycle wait for each other to launch, so administrators don't configure one.
		// An application that waits to launch counts as started, so its stop stops its dependents as the stop of a running one does, also a
		// dependent that runs without it under --stop-on-dependency-failure=false. An application that an administrator stopped doesn't
		// launch, also when an update since left it waiting to launch. A stop in progress without the block of an administrator, like the stop of an
		// environment restart, can launch the application again when it ends, so this stop joins it and saves the block before waiting for it. A
		// stop that failed before it reached the process, like one that failed to stop a dependent, leaves the process to this stop.
		if (pApplication->m_bStopped && !pApplication->m_bStopIncomplete && (pApplication->m_bPreventLaunch_User || (!pApplication->m_bAutoStart && !pApplication->m_bPendingStop)))
			co_return Auditor.f_Exception("Application already stopped");

		bool bWaitedToLaunch = pApplication->m_bStopped;

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_PreventLaunchUser).f_Wrap();

		NStr::CStr Error = pThis->fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
			Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application");

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		// The status of an application that waited to launch tells what it waited for, which the dependency checks no longer update once it is
		// stopped.
		if (bWaitedToLaunch)
			pThis->fp_AppLaunchStateChanged(pApplication, "Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Restart(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationRestart"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Restart application", Permissions) % "Permission denied restarting application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application restart, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application restart, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		// A restart refused during shutdown doesn't stop the application first. The checks below cover a shutdown that starts during the stop. The
		// distributed app sets its flag before it prepares for shutdown, which can suspend before mp_bStoppingApp is set.
		if (pThis->mp_bStoppingApp || pThis->mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_None).f_Wrap();

		NStr::CStr Error = pThis->fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
			Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application");

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		TCAsyncResult<CAppLaunchResult> Result = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!Result)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			pThis->fp_LaunchWhenDependenciesSatisfied(pApplication);
			co_return Auditor.f_Exception(fg_Format("Failed to launch app. Might retry periodically. {}", Result.f_GetExceptionStr()));
		}

		if (Result->m_StartupError)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			co_return Auditor.f_Exception(fg_Format("Application startup failed: {}", Result->m_StartupError));
		}

		Auditor.f_Info(fg_Format("Restarted '{}'", _Name));

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}
}

#ifdef DPlatformFamily_Linux
namespace NMib::NCloud
{
	// Reads the executable's digest for a later capability retry. Can block on file I/O.
	NStr::CStr fg_AppManager_LowPortExecutableDigest(NStr::CStr const &_Path)
	{
		return NFile::CFile::fs_GetFileChecksum_SHA256(_Path).f_GetString();
	}

	// Blocks on file I/O and throws if the file cannot be read. Returns the path for setcap only if the executable is a regular file, neither
	// the executable nor a parent below _Directory is linked, and its digest matches _InstalledDigest. Otherwise returns an empty path.
	NStr::CStr fg_AppManager_InstalledLowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable, NStr::CStr const &_InstalledDigest)
	{
		NStr::CStr Path = fg_AppManager_LowPortExecutablePath(_Directory, _Executable);
		if (Path.f_IsEmpty())
			return {};

		// A FIFO read would block without a writer.
		if (NFile::CFileBeneath::fs_GetType(_Directory, _Executable) != NFile::EFileBeneathType::mc_File)
			return {};

		if (fg_AppManager_LowPortExecutableDigest(Path) != _InstalledDigest)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Not setting the capabilities of the low port executable '{}', which changed after its install", Path);
			return {};
		}

		return Path;
	}
}
#endif
