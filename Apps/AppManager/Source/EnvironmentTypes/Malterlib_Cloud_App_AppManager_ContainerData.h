// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "Malterlib_Cloud_App_AppManager_Container.h"

namespace NMib::NCloud::NAppManager
{
	enum class EContainerDataStorage : uint8
	{
		mc_HostDirectory // Linux can keep the data in the host filesystem under an encrypted parent.
		, mc_NamedVolume // The runtimes on macOS need the filesystem inside their VM.
		, mc_ColimaImage // An image in the environment storage on the host, which the Colima VM mounts.
	};

	enum class EContainerDataDeletion : uint8
	{
		mc_NothingDeleted
		, mc_ReportedMissing
		, mc_Deleted
	};

	struct CContainerDataOptions
	{
		CStr f_MountSource() const;

		EContainerDataStorage m_Storage = EContainerDataStorage::mc_HostDirectory;
		CContainerRuntime m_Runtime;
		CStr m_EnvironmentName;
		CStr m_VolumeName;
		CStr m_CleanupContainerName;
		CStr m_Owner;                                              /// The label of the cleanup container
		CStr m_Image;
		CColimaDataVolume m_ColimaVolume;
		CColimaEnvironmentDirectories m_Directories;
		uint64 m_ColimaImageGB = 0;
		TCActor<CContainerActor> m_Container;
		TCActor<CProcessLauncherActor> m_Launcher;
		TCActor<CColimaSystemActor> m_ColimaSystem;
		TCSharedPointer<NAtomic::TCAtomic<bool>> m_pAbortFileWork; /// Shutdown sets it.
	};

	struct CContainerDataActor : public CActor
	{
		CContainerDataActor(CContainerDataOptions &&_Options);

		TCFuture<void> f_Prepare();
		TCFuture<bool> f_ExistsInRuntime();
		TCFuture<bool> f_PrepareDelete();
		TCFuture<EContainerDataDeletion> f_Delete();

	private:
		using CLaunchResult = CProcessLaunchActor::CSimpleLaunchResult;

		static void fsp_PrepareHostDirectory(CStr const &_DataDirectory);

		TCFuture<void> fp_PrepareNamedVolume();
		TCFuture<EContainerDataDeletion> fp_DeleteInCleanupContainer();
		TCFuture<EContainerDataDeletion> fp_DeleteNamedVolume();
		TCFuture<EContainerDataDeletion> fp_DeleteColimaImage();
		TCFuture<CStr> fp_InspectMissingVolume();
		TCFuture<CLaunchResult> fp_RunShortCommand(TCVector<CStr> _Arguments, CStr _LogName);
		TCFuture<CLaunchResult> fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName);
		CProcessLaunchActor::CSimpleLaunch fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const;

		CContainerDataOptions const mp_Options;
	};
}
