// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_ContainerData.h"

namespace NMib::NCloud::NAppManager
{
	CStr CContainerDataOptions::f_MountSource() const
	{
		switch (m_Storage)
		{
		case EContainerDataStorage::mc_HostDirectory: return m_Directories.m_DataDirectory / "Root";
		case EContainerDataStorage::mc_ColimaImage: return m_ColimaVolume.m_MountPath;
		case EContainerDataStorage::mc_NamedVolume: break;
		}

		return m_VolumeName;
	}

	CContainerDataActor::CContainerDataActor(CContainerDataOptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	TCFuture<void> CContainerDataActor::f_Prepare()
	{
		switch (mp_Options.m_Storage)
		{
		case EContainerDataStorage::mc_HostDirectory:
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						(
							g_Dispatch(BlockingActorCheckout) / [DataDirectory = mp_Options.m_Directories.m_DataDirectory]()
							{
								fsp_PrepareHostDirectory(DataDirectory);
							}
						)
						% "Failed to create the environment data directory"
					)
				;
			}
			break;
		case EContainerDataStorage::mc_NamedVolume: co_await fp_PrepareNamedVolume(); break;
		case EContainerDataStorage::mc_ColimaImage:
			{
				co_await mp_Options.m_ColimaSystem
					(
						&CColimaSystemActor::f_PrepareDataVolume
						, mp_Options.m_ColimaVolume
						, mp_Options.m_ColimaImageGB
						, mp_Options.m_Directories
						, "Environment/{}/DataVolumeImage"_f << mp_Options.m_EnvironmentName
					)
				;
			}
			break;
		}

		co_return {};
	}

	TCFuture<bool> CContainerDataActor::f_ExistsInRuntime()
	{
		if (mp_Options.m_Storage == EContainerDataStorage::mc_HostDirectory)
			co_return false;

		if (mp_Options.m_Storage == EContainerDataStorage::mc_ColimaImage)
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_return co_await
				(
					g_Dispatch(BlockingActorCheckout) / [ImagePath = mp_Options.m_ColimaVolume.m_ImagePath]()
					{
						return CFile::fs_FileExists(ImagePath) || CFile::fs_FileExists(ImagePath + ".tmp");
					}
				)
			;
		}

		auto Result = co_await
			(
				fp_RunShortCommand(fg_CreateVector<CStr>("volume", "inspect", mp_Options.m_VolumeName), "DataVolumeInspect")
				% CStr("Failed to inspect the data volume '{}'"_f << mp_Options.m_VolumeName)
			)
		;
		if (Result.m_ExitCode == 0)
			co_return true;

		CStr ErrorOutput = CStr(Result.f_GetCombinedOut().f_Trim());
		if (mp_Options.m_Runtime.f_ReportsMissingVolume(ErrorOutput))
			co_return false;

		co_return DMibErrorInstance("Failed to inspect the data volume '{}': {}"_f << mp_Options.m_VolumeName << ErrorOutput);
	}

	TCFuture<bool> CContainerDataActor::f_PrepareDelete()
	{
		switch (mp_Options.m_Storage)
		{
		case EContainerDataStorage::mc_HostDirectory:
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				bool bHasRoot = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [DataRoot = mp_Options.m_Directories.m_DataDirectory / "Root"]()
						{
							if (!CFile::fs_FileExists(DataRoot, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
								return false;

							// Remove an empty data root directly so cleanup can proceed without the container image.
							try
							{
								CFile::fs_DeleteDirectory(DataRoot);
							}
							catch (CExceptionFile const &_Exception)
							{
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Using a cleanup container to delete data at '{}'. {}", DataRoot, _Exception);

								return true;
							}

							return false;
						}
					)
				;

				if (!bHasRoot)
					co_return false;

				// Remove any earlier cleanup container first. Ending its client during shutdown can leave it running.
				co_await mp_Options.m_Container(&CContainerActor::f_RemoveOwn, mp_Options.m_CleanupContainerName);
			}
			break;
		case EContainerDataStorage::mc_NamedVolume: co_return co_await f_ExistsInRuntime();
		case EContainerDataStorage::mc_ColimaImage:
			{
				co_await
					(
						mp_Options.m_ColimaSystem(&CColimaSystemActor::f_UnmountDataVolume, mp_Options.m_ColimaVolume, "Environment/{}/DataVolumeUnmount"_f << mp_Options.m_EnvironmentName)
						% CStr("Failed to delete the data of environment '{}'"_f << mp_Options.m_EnvironmentName)
					)
				;
			}
			break;
		}

		co_return true;
	}

	TCFuture<EContainerDataDeletion> CContainerDataActor::f_Delete()
	{
		switch (mp_Options.m_Storage)
		{
		case EContainerDataStorage::mc_HostDirectory: co_return co_await fp_DeleteInCleanupContainer();
		case EContainerDataStorage::mc_NamedVolume: co_return co_await fp_DeleteNamedVolume();
		case EContainerDataStorage::mc_ColimaImage: break;
		}

		co_return co_await fp_DeleteColimaImage();
	}

	// Keep the host-side data directory private. Guest application accounts access the mounted directory below it, where they can traverse
	// without granting that access on the host.
	void CContainerDataActor::fsp_PrepareHostDirectory(CStr const &_DataDirectory)
	{
		constexpr EFileAttrib c_PrivateAttributes = EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;

		if (!CFile::fs_FileExists(_DataDirectory, EFileAttrib_Directory))
			CFile::fs_CreateDirectory(_DataDirectory);
		CFile::fs_SetAttributes(_DataDirectory, c_PrivateAttributes);

		CStr Root = _DataDirectory / "Root";
		if (CFile::fs_FileExists(Root, EFileAttrib_Directory))
			return;

		CFile::fs_CreateDirectory(Root);
		CFile::fs_SetAttributes(Root, c_PrivateAttributes | EFileAttrib_GroupRead | EFileAttrib_GroupExecute | EFileAttrib_EveryoneRead | EFileAttrib_EveryoneExecute);
	}

	TCFuture<void> CContainerDataActor::fp_PrepareNamedVolume()
	{
		auto InspectResult = co_await fp_RunShortCommand(fg_CreateVector<CStr>("volume", "inspect", mp_Options.m_VolumeName), "DataVolumeInspect").f_Wrap();
		if (InspectResult && InspectResult->m_ExitCode == 0)
			co_return {};

		// Request a journaled filesystem for the named volume because sudden host loss can corrupt an unjournaled one.
		auto Result = co_await fp_RunShortCommand(fg_CreateVector<CStr>("volume", "create", "--opt", "journal=ordered", mp_Options.m_VolumeName), "DataVolumeCreate").f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return {};

		co_return DMibErrorInstance
			(
				"Failed to create the environment data volume '{}': {}"_f << mp_Options.m_VolumeName << (Result ? CStr(Result->f_GetCombinedOut().f_Trim()) : Result.f_GetExceptionStr())
			)
		;
	}

	// Remove Linux container data through a cleanup container because ownership belongs to guest accounts. The cleanup operates in that
	// container's filesystem namespace and uses the configured image.
	TCFuture<EContainerDataDeletion> CContainerDataActor::fp_DeleteInCleanupContainer()
	{
		auto Result = co_await fp_RunCommandEndedAtShutdown
			(
				fg_CreateVector<CStr>
				(
					"run"
					, "--rm"
					, "--name"
					, mp_Options.m_CleanupContainerName
					, "--label"
					, "{}={}"_f << gc_pContainerOwnerLabel << mp_Options.m_Owner
					, "--user"
					, "0:0"
					, "--network"
					, "none"
					, "--volume"
					, "{}:/MalterlibCleanup"_f << mp_Options.m_Directories.m_DataDirectory
					, "--entrypoint"
					, "rm"
					, mp_Options.m_Image
					, "-rf"
					, "/MalterlibCleanup/Root"
				)
				, "DataDelete"
			)
			.f_Wrap()
		;

		if (Result && Result->m_ExitCode == 0)
			co_return EContainerDataDeletion::mc_Deleted;

		CStr Error;
		if (Result)
			Error = "status {}: {}"_f << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim());
		else
			Error = Result.f_GetExceptionStr();

		co_return DMibErrorInstance
			(
				"Failed to delete the data of environment '{}', which can be partly deleted. Remove the environment again with --delete-application-data to finish: {}"_f
				<< mp_Options.m_EnvironmentName
				<< Error
			)
		;
	}

	TCFuture<EContainerDataDeletion> CContainerDataActor::fp_DeleteNamedVolume()
	{
		auto Result = co_await fp_RunCommandEndedAtShutdown(fg_CreateVector<CStr>("volume", "rm", mp_Options.m_VolumeName), "DataVolumeRemove").f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return EContainerDataDeletion::mc_Deleted;

		CStr Error = Result ? CStr(Result->f_GetCombinedOut().f_Trim()) : Result.f_GetExceptionStr();
		bool bMissing = Result && mp_Options.m_Runtime.f_ReportsMissingVolume(Error);

		// Inspect after an AppleContainer removal error that did not match. Both commands use the same matcher, which accepts generic not-found text.
		if (Result && !bMissing && mp_Options.m_Runtime.f_IsAppleContainer())
		{
			CStr MissingReport = co_await fp_InspectMissingVolume();
			if (!MissingReport.f_IsEmpty())
			{
				bMissing = true;
				Error = MissingReport;
			}
		}

		if (!bMissing)
		{
			co_return DMibErrorInstance
				(
					"Failed to remove the data volume '{}', which can be partly removed. Remove the environment again with --delete-application-data to finish: {}"_f
					<< mp_Options.m_VolumeName
					<< Error
				)
			;
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Assuming data volume '{}' is missing after a runtime error. {}", mp_Options.m_VolumeName, Error);

		co_return EContainerDataDeletion::mc_ReportedMissing;
	}

	// Wait to delete the Colima backing file until the unmount preparation has completed. Check the shutdown flag before deleting the image
	// or its temporary file.
	TCFuture<EContainerDataDeletion> CContainerDataActor::fp_DeleteColimaImage()
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_return co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [ImagePath = mp_Options.m_ColimaVolume.m_ImagePath, pAbort = mp_Options.m_pAbortFileWork]()
					{
						if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							return EContainerDataDeletion::mc_NothingDeleted;

						auto Deletion = EContainerDataDeletion::mc_NothingDeleted;
						for (auto &Path : {ImagePath, CStr(ImagePath + ".tmp")})
						{
							if (!CFile::fs_FileExists(Path))
								continue;

							CFile::fs_DeleteFile(Path);
							Deletion = EContainerDataDeletion::mc_Deleted;
						}

						return Deletion;
					}
				)
				% "Failed to remove the data volume image, so the application data is kept"
			)
		;
	}

	TCFuture<CStr> CContainerDataActor::fp_InspectMissingVolume()
	{
		auto Result = co_await fp_RunShortCommand(fg_CreateVector<CStr>("volume", "inspect", mp_Options.m_VolumeName), "DataVolumeInspect").f_Wrap();
		if (!Result)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to inspect the data volume '{}': {}", mp_Options.m_VolumeName, Result.f_GetExceptionStr());
			co_return {};
		}

		CStr Output = CStr(Result->f_GetCombinedOut().f_Trim());
		if (Result->m_ExitCode == 0 || !mp_Options.m_Runtime.f_ReportsMissingVolume(Output))
			co_return {};

		co_return fg_Move(Output);
	}

	auto CContainerDataActor::fp_RunShortCommand(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchShortCommand, fp_Command(fg_Move(_Arguments), _LogName), CProcessLauncherActor::mc_ShortCommandTimeout);
	}

	auto CContainerDataActor::fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fp_Command(fg_Move(_Arguments), _LogName));
	}

	CProcessLaunchActor::CSimpleLaunch CContainerDataActor::fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		return mp_Options.m_Runtime.f_Command(fg_Move(_Arguments), "Environment/{}/{}"_f << mp_Options.m_EnvironmentName << _LogName);
	}
}
