// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/File/FileBeneath>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<TCVector<CStr>> CAppManagerActor::fp_AddApplication_InstallInEnvironment(TCSharedPointer<CAddApplicationState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentStagingStorage(*State.m_pRemoteStorageEnvironment); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (fp_RebootRefusesGuestWork())
			co_return Auditor.f_Exception("The host is about to reboot");

		// Wait for host staging writes before closing encrypted storage so they cannot reach the unencrypted mount point.
		auto HostStaging = State.m_pRemoteStorageEnvironment->f_HoldForHostStaging();

		CStr UnpackRoot = mp_pEnvironmentManager->f_GetEnvironmentStorageDirectory(*State.m_pRemoteStorageEnvironment) / ".AppStage" / pApplication->m_Name / "Unpack";
		CStr UnpackDirectory = UnpackRoot / fg_FastRandomID();

		// Wait for the cleanup before the name of the application can be used again, since the next add unpacks in the same root
		auto CleanupUnpack = co_await fg_AsyncDestroy
			(
				g_BlockingActorSubscription / [UnpackRoot]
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
			)
		;

		TCVector<CStr> Files = co_await fp_AddApplication_UnpackForEnvironment(_pState, UnpackRoot, UnpackDirectory);

		HostStaging.f_Release();

		TCSharedPointerSupportWeak<CUpdateApplicationState> pStageState = fg_Construct();
		pStageState->m_pApplication = pApplication;
		pStageState->m_pRemoteStorageEnvironment = State.m_pRemoteStorageEnvironment;
		pStageState->m_fOnInfo = State.m_Params.m_fOnInfo;
		pStageState->m_TempraryPath = UnpackDirectory;
		pStageState->m_Files = Files;
		pStageState->m_pVersionInfo = fg_Construct(pApplication->m_LastInstalledVersionInfo);

		auto InstallGuestWait = State.m_pPendingInstallEnvironment->f_HoldForInstallGuestWait();

		co_await (mp_pEnvironmentManager->f_StageApplicationInEnvironment(pStageState, State.m_pRemoteStorageEnvironment) % "Failed to stage the application in the environment" % Auditor);

		CAppManagerEnvironmentInterface::CApplicationApply Apply;
		Apply.m_Name = pApplication->m_Name;
		Apply.m_StageID = pStageState->m_AgentStageID;
		Apply.m_Files = Files;
		Apply.m_RunAsUser = pApplication->m_Settings.m_RunAsUser;
		Apply.m_RunAsGroup = pApplication->m_Settings.m_RunAsGroup;
		Apply.m_bRunAsUserHasShell = pApplication->m_Settings.m_bRunAsUserHasShell;
		Apply.m_bFailOnExisting = !State.m_Params.m_bForceInstall;
		if (pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_IsValid())
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to encode the extra info of the version" % Auditor);
			Apply.m_VersionExtraInfo = pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_ToString(nullptr);
		}

		if (!State.m_pRemoteStorageEnvironment->m_AgentInterface)
			co_return Auditor.f_Exception(fg_Format("The agent of environment '{}' disconnected before the application files were applied", State.m_pRemoteStorageEnvironment->m_Name));

		if (State.m_pRemoteStorageEnvironment->f_RefusesFileApplies())
			co_return Auditor.f_Exception(fg_Format("Environment '{}' stopped before the application files were applied", State.m_pRemoteStorageEnvironment->m_Name));

		// Refuse a new apply on the distributed app's shutdown flag. An apply that starts before guest admission closes can be interrupted
		// when the VM stops.
		if (mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		if (fp_RebootRefusesGuestWork())
			co_return Auditor.f_Exception("The host is about to reboot");

		// Wait for the file-apply reply under its own deadline. A lost reply can leave the host without an installed record even when the
		// guest has written files, and a retry can require --force-install.
		auto FileApply = State.m_pRemoteStorageEnvironment->f_HoldForFileApply();

		auto ApplyResult = co_await State.m_pRemoteStorageEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ApplyApplicationFiles)
			(fg_Move(Apply))
			.f_Timeout(60.0 * 60.0, "Timed out applying the application files in the environment (1 hour)")
			.f_Wrap()
		;

		if (!ApplyResult)
		{
			co_return Auditor.f_Exception
				(
					fg_Format("Failed to apply the application files in the environment: {}", fg_AppManager_SanitizeGuestError(ApplyResult.f_GetExceptionStr(), 16 * 1024))
				)
			;
		}

		pStageState->m_AgentStageCleanup.f_Clear();
		FileApply.f_Release();
		InstallGuestWait.f_Release();

		co_await fg_Move(CleanupUnpack);

		co_return fg_Move(Files);
	}

	TCFuture<TCVector<CStr>> CAppManagerActor::fp_AddApplication_UnpackForEnvironment(TCSharedPointer<CAddApplicationState> _pState, CStr _UnpackRoot, CStr _UnpackDirectory)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [_UnpackRoot]
					{
						if (CFile::fs_FileExists(_UnpackRoot))
							CFile::fs_DeleteDirectoryRecursive(_UnpackRoot);
					}
					% "Failed to unpack application"
					% Auditor
				)
			;
		}

		CStr UnpackSource = co_await
			(
				fp_PreparePackageSource(State.m_SourcePath, _UnpackDirectory, pApplication->m_Name, State.m_Params.m_fOnInfo, pApplication) % "Failed to unpack application" % Auditor
			)
		;

		CPackageInstaller::COptions Options;
		Options.m_Source = UnpackSource;
		Options.m_Destination = _UnpackDirectory;
		Options.m_Settings = pApplication->m_Settings;
		Options.m_pUniqueUserGroup = mp_pUniqueUserGroup;
		Options.m_pAbort = mp_pAbortFileReplacements;
		Options.m_bEnvironmentManagedStorage = true;

		// Leave ownership unset during host extraction. The agent resolves the actual user and group in the guest.
		Options.m_Settings.m_RunAsUser = {};
		Options.m_Settings.m_RunAsGroup = {};

		auto BlockingActorCheckout = fg_BlockingActor();

		co_return co_await
			(
				g_Dispatch(BlockingActorCheckout)
				/ [Options = fg_Move(Options)]() mutable
				{
					return CPackageInstaller(fg_Move(Options)).f_Install();
				}
				% "Failed to unpack application"
				% Auditor
			)
		;
	}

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
			// If the parent was removed during a wait, the path can now refer to the unencrypted mount point
			auto CheckParent = co_await fg_OnResume
				(
					[&]() -> CExceptionPointer
					{
						auto *pParent = pApplication->m_pParentApplication;
						if (pApplication->f_IsChildApp() && (!pParent || pParent->m_bForceRemoving || pParent->f_EncryptionClosing() || !pParent->f_EncryptionOpened()))
						{
							return Auditor.f_Exception
								(
									fg_Format
									(
										"Parent application '{}' was removed or closed its encrypted storage while the application was added"
										, pApplication->m_Settings.m_ParentApplication
									)
								)
							;
						}

						return {};
					}
				)
			;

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
		Options.m_AllowExist[Directory / mcp_pVMImagesDirectory];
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
