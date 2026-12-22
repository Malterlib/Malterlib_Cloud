// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_ContainerData.h"

namespace NMib::NCloud::NAppManager
{
	CStr CContainerDataOptions::f_MountSource() const
	{
		return m_DataDirectory / "Root";
	}

	CContainerDataActor::CContainerDataActor(CContainerDataOptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	TCFuture<void> CContainerDataActor::f_Prepare()
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [DataDirectory = mp_Options.m_DataDirectory]()
					{
						fsp_PrepareHostDirectory(DataDirectory);
					}
				)
				% "Failed to create the environment data directory"
			)
		;

		co_return {};
	}

	// Releases the data for f_Delete, without deleting any of it. Returns false if the data directory on the host has no Root directory or an empty one,
	// which it removes.
	TCFuture<bool> CContainerDataActor::f_PrepareDelete()
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		bool bHasRoot = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [DataRoot = mp_Options.m_DataDirectory / "Root"]()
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
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The data in '{}' is deleted in a container: {}", DataRoot, _Exception);

						return true;
					}

					return false;
				}
			)
		;

		if (!bHasRoot)
			co_return false;

		// Ending the command of a deletion, as shutdown does, can leave the container that the runtime runs for it deleting the data
		co_await mp_Options.m_Container(&CContainerActor::f_RemoveNamed, mp_Options.m_CleanupContainerName);

		co_return true;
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

	// Deletes the data as root in a container, since it can belong to guest accounts that the AppManager may not be able to remove it for. Links
	// resolve inside the namespace of that container, and rm doesn't follow them. It runs the image of the environment, so when the runtime can't get
	// the image, the deletion fails and keeps the data for a retry. Shutdown ends the command, whose container can then go on deleting, so a failure
	// can leave the data partly deleted.
	TCFuture<void> CContainerDataActor::f_Delete()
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
					, "{}:/Data"_f << mp_Options.m_DataDirectory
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
			co_return {};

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

	auto CContainerDataActor::fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fp_Command(fg_Move(_Arguments), _LogName));
	}

	CProcessLaunchActor::CSimpleLaunch CContainerDataActor::fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		return mp_Options.m_Runtime.f_Command(fg_Move(_Arguments), "Environment/{}/{}"_f << mp_Options.m_EnvironmentName << _LogName);
	}
}
