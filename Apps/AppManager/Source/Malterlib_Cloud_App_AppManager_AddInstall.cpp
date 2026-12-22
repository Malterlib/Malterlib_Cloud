// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/File/FileBeneath>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<TCVector<CStr>> CAppManagerActor::fp_AddApplication_InstallOnHost(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;
		CStr Directory = pApplication->f_GetDirectory();

		// Stage extraction inside the application directory so files can move on the same filesystem. Forced-install preflight checks
		// for conflicts before replacing existing application entries.
		CStr ArchiveUnpackRoot = Directory / mcp_pArchiveUnpackDirectory;
		CStr ArchiveUnpackName = fg_FastRandomID();
		CStr ArchiveUnpackDirectory = ArchiveUnpackRoot / ArchiveUnpackName;
		CStr UnpackSource;

		auto CleanupArchiveUnpack = co_await fg_AsyncDestroyLogError
			(
				[ArchiveUnpackRoot, ArchiveUnpackName, pAbort = mp_pAbortFileReplacements]() -> TCFuture<void>
				{
					auto BlockingActorCheckout = fg_BlockingActor();

					co_await
						(
							g_Dispatch(BlockingActorCheckout) / [ArchiveUnpackRoot, ArchiveUnpackName, pAbort]
							{
								fsp_CleanUpArchiveUnpack(ArchiveUnpackRoot, ArchiveUnpackName, pAbort.f_Get());
							}
						)
					;

					co_return {};
				}
			)
		;

		if (!State.m_bNullApplication)
		{
			// Recheck that the parent still exists before installing. If it was removed during the download, the path can now refer to the
			// unencrypted mount point.
			if (pApplication->f_IsChildApp() && (!pApplication->m_pParentApplication || !pApplication->m_pParentApplication->f_EncryptionOpened()))
			{
				co_return Auditor.f_Exception
					(
						fg_Format("Parent application '{}' was removed or closed its encrypted storage while the application was added", pApplication->m_Settings.m_ParentApplication)
					)
				;
			}

			UnpackSource = co_await
				(
					fp_PreparePackageSource(State.m_SourcePath, ArchiveUnpackDirectory, pApplication->m_Name, State.m_Params.m_fOnInfo, pApplication)
					% "Failed to unpack application"
					% Auditor
				)
			;
			if (UnpackSource.f_IsEmpty())
				UnpackSource = ArchiveUnpackDirectory;
		}

		CPackageInstaller::COptions Options;
		Options.m_Source = UnpackSource;
		Options.m_Destination = Directory;
		Options.m_Settings = pApplication->m_Settings;
		Options.m_pUniqueUserGroup = mp_pUniqueUserGroup;
		Options.m_pAbort = mp_pAbortFileReplacements;
		Options.m_bForceInstall = State.m_Params.m_bForceInstall;
		Options.m_bMoveSourceFiles = UnpackSource == ArchiveUnpackDirectory;

		Options.m_AllowExist[Directory / mcp_pEnvironmentStorageDirectory];
		Options.m_AllowExist[Directory + "/lost+found"];
		Options.m_AllowExist[Directory + "/.home"];
		Options.m_AllowExist[Directory + "/.tmp"];
		Options.m_AllowExist[ArchiveUnpackRoot];
		if (!State.m_pDownloadDirectory->f_IsEmpty())
			Options.m_AllowExist[CFile::fs_GetPath(*State.m_pDownloadDirectory)];

		auto BlockingActorCheckout = fg_BlockingActor();
		auto [Files, LowPortExecutablesToGrant] = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [pApplication, Options = fg_Move(Options), fOnInfo = State.m_Params.m_fOnInfo, bNullPackage = State.m_bNullApplication]
				() mutable -> TCTuple<TCVector<CStr>, TCMap<CStr, CStr>>
				{
					CStr Directory = Options.m_Destination;
					auto pUniqueUserGroup = Options.m_pUniqueUserGroup;
					auto pAbort = Options.m_pAbort;

					fsp_CreateApplicationUserGroup(pApplication->m_Settings, fOnInfo, Directory / ".home", pUniqueUserGroup);

					TCVector<CStr> Files;
					if (!bNullPackage)
						Files = CPackageInstaller(fg_Move(Options)).f_Install();

					auto LowPortExecutablesToGrant = fsp_UpdateApplicationFilePermissions
						(
							Directory
							, pApplication
							, pApplication->m_Settings
							, pApplication->m_LastInstalledVersionInfo
							, pApplication->m_Files
							, pUniqueUserGroup
							, fOnInfo
							, EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup
							, pAbort.f_Get()
						)
					;

					return {fg_Move(Files), fg_Move(LowPortExecutablesToGrant)};
				}
				% "Failed to unpack application" % Auditor
			)
		;

		pApplication->m_LowPortExecutablesToGrant = fg_Move(LowPortExecutablesToGrant);

		co_return fg_Move(Files);
	}

	// Delete an archive's staging directory. This call blocks on file I/O. On POSIX, make extracted directories writable for cleanup and
	// stop at the next entry on cancellation. On Windows, recursive deletion runs in one
	// call.
	void CAppManagerActor::fsp_CleanUpArchiveUnpack(CStr const &_UnpackRoot, CStr const &_UnpackName, NAtomic::TCAtomic<bool> const *_pAbort)
	{
		CStr UnpackDirectory = _UnpackRoot / _UnpackName;

		try
		{
			if (CFile::fs_FileExists(UnpackDirectory, EFileAttrib_Directory))
				fsp_GiveOwnerAccessToDirectories(UnpackDirectory, _pAbort);

			if (CFile::fs_FileExists(UnpackDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
			{
#ifdef DPlatformFamily_Windows
				CFile::fs_DeleteDirectoryRecursive(UnpackDirectory);
#else
				auto fCheckAbort = [&]
					{
						if (_pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							DMibError("The AppManager is stopping");
					}
				;

				CFileBeneath::fs_DeleteRecursive(_UnpackRoot, _UnpackName, fCheckAbort);
#endif
			}

			if (CFile::fs_FileExists(_UnpackRoot) && CFile::fs_FindFiles(_UnpackRoot / "*", EFileAttrib_File | EFileAttrib_Directory).f_IsEmpty())
				CFile::fs_DeleteDirectory(_UnpackRoot);
		}
		catch (CExceptionFile const &_Exception)
		{
			[[maybe_unused]] auto &Exception = _Exception;
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to clean up the application unpack: {}", Exception);
		}
		catch (NException::CException const &_Exception)
		{
			if (!_pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
				throw;

			[[maybe_unused]] auto &Exception = _Exception;
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The AppManager is stopping, so the application unpack '{}' is left partly deleted: {}", UnpackDirectory, Exception);
		}
	}
}
