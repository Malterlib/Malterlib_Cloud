// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CContainerRuntime CAppManagerActor::CEnvironmentManager::f_GetContainerRuntime(CEnvironment const &_Environment)
	{
		return CContainerRuntime(_Environment.m_Settings, mp_pThis->mp_State.m_RootDirectory);
	}

	CStr CAppManagerActor::CEnvironmentManager::f_GetContainerName(CEnvironment const &_Environment)
	{
		return fg_AppManager_EnvironmentContainerName(mp_pThis->mp_pUniqueUserGroup->f_TransformUserGroup(_Environment.m_Name));
	}

	TCFuture<CStr> CAppManagerActor::CEnvironmentManager::f_GetContainerID(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		co_return co_await fp_GetContainer(*_pEnvironment)(&CContainerActor::f_GetOwnID);
	}

	// A running container keeps the directory it mounted at its start, so it would go on writing below encrypted storage that is mounted there later. The
	// reservation of the added application keeps environments with such a mount from starting.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_ReleaseNewEncryptedStorage(TCSharedPointer<CApplication> _pApplication)
	{
		if (_pApplication->m_Settings.m_EncryptionStorage.f_IsEmpty() || _pApplication->f_IsChildApp())
			co_return {};

		CStr Directory = _pApplication->f_GetDirectory();

		TCVector<TCSharedPointer<CEnvironment>> SurvivingContainers;
		for (auto &pEnvironment : m_Environments)
		{
			auto &Settings = pEnvironment->m_Settings;
			if (!Settings.f_Traits().m_bReportsMounts)
				continue;

			bool bMounted = false;
			for (auto &Mount : pEnvironment->m_InstanceState.m_ContainerMounts)
				bMounted = bMounted || fg_AppManager_PathsOverlap(Mount, Directory);

			bool bMounts = bMounted;
			for (auto &Mount : Settings.m_ContainerExtraMounts)
				bMounts = bMounts || fg_AppManager_PathsOverlap(Settings.m_ContainerExtraMounts.fs_GetKey(Mount), Directory);

			// Mounts that were configured after the start are not in the container yet
			if ((bMounts && pEnvironment->m_bStarting) || (bMounted && (pEnvironment->f_IsStarted() || pEnvironment->m_bStopping)))
			{
				co_return DMibErrorInstance
					(
						"Environment '{}' mounts the directory of application '{}'. Stop the environment while the encrypted storage is set up."_f
						<< pEnvironment->m_Name
						<< _pApplication->m_Name
					)
				;
			}

			if (bMounted)
				SurvivingContainers.f_Insert(fg_TempCopy(pEnvironment));
		}

		// A container can still run after an AppManager crash or a stop that failed
		for (auto &pEnvironment : SurvivingContainers)
			co_await (fp_GetContainer(*pEnvironment)(&CContainerActor::f_Stop) % CStr("Failed to stop the container of environment '{}'"_f << pEnvironment->m_Name));

		co_return {};
	}

	CContainerOptions CAppManagerActor::CEnvironmentManager::fp_GetContainerOptions(CEnvironment const &_Environment)
	{
		CContainerOptions Options;
		Options.m_Runtime = f_GetContainerRuntime(_Environment);
		Options.m_EnvironmentName = _Environment.m_Name;
		Options.m_ContainerName = f_GetContainerName(_Environment);
		Options.m_Owner = "{}:{}"_f << mp_pThis->mp_State.m_RootDirectory << _Environment.m_Name;
		Options.m_Image = _Environment.m_Settings.m_ContainerImage;
		Options.m_Launcher = mp_pThis->mp_Shutdown.f_Launcher();
		Options.m_ColimaSystem = mp_ColimaSystem;
#ifdef DPlatformFamily_macOS
		Options.m_AppleContainerSystem = mp_AppleContainerSystem;
#endif

		return Options;
	}

	CContainerDataOptions CAppManagerActor::CEnvironmentManager::fp_GetContainerDataOptions(CEnvironment const &_Environment)
	{
		CStr TransformedName = mp_pThis->mp_pUniqueUserGroup->f_TransformUserGroup(_Environment.m_Name);

		CContainerDataOptions Options;
		Options.m_Runtime = f_GetContainerRuntime(_Environment);
		Options.m_EnvironmentName = _Environment.m_Name;
		Options.m_VolumeName = "mib-env-{}-data"_f << TransformedName;
		Options.m_CleanupContainerName = fg_AppManager_DataDeleteContainerName(TransformedName);
		Options.m_Owner = "{}:{}"_f << mp_pThis->mp_State.m_RootDirectory << _Environment.m_Name;
		Options.m_Image = _Environment.m_Settings.m_ContainerImage;
		Options.m_Directories = fp_GetColimaEnvironmentDirectories(_Environment);
		Options.m_Container = fp_GetContainer(_Environment);
		Options.m_Launcher = mp_pThis->mp_Shutdown.f_Launcher();
		Options.m_ColimaSystem = mp_ColimaSystem;
		Options.m_pAbortFileWork = mp_pThis->mp_pAbortFileReplacements;

#ifdef DPlatformFamily_macOS
		Options.m_Storage = Options.m_Runtime.m_bColimaSystem ? EContainerDataStorage::mc_ColimaImage : EContainerDataStorage::mc_NamedVolume;
#endif

		if (Options.m_Storage == EContainerDataStorage::mc_ColimaImage)
		{
			// Keep the backing image in host environment storage so application files survive a rebuild of the shared VM.
			Options.m_ColimaVolume.m_Name = Options.m_VolumeName;
			Options.m_ColimaVolume.m_ImagePath = Options.m_Directories.m_DataDirectory / "DataDisk.img";
			Options.m_ColimaVolume.m_MountPath = "/mnt/malterlib/{}"_f << Options.m_VolumeName;
			Options.m_ColimaImageGB = _Environment.m_Settings.m_VMDataDiskGB ? _Environment.m_Settings.m_VMDataDiskGB : 64;
		}

		return Options;
	}

	CContainerEnvironmentOptions CAppManagerActor::CEnvironmentManager::fp_GetContainerEnvironmentOptions(CEnvironment const &_Environment)
	{
		CContainerEnvironmentOptions Options;
		Options.m_Container = fp_GetContainerOptions(_Environment);
		Options.m_Data = fp_GetContainerDataOptions(_Environment);
		Options.m_AgentDirectory = fp_GetEnvironmentAgentDirectory(_Environment);
		Options.m_LocalHost = mp_pThis->mp_State.m_LocalAddress.f_GetHost();
		Options.m_HostID = mp_pThis->mp_State.m_HostID;
		Options.m_bImagePulled = !_Environment.m_JustPulledImage.f_IsEmpty() && _Environment.m_JustPulledImage == _Environment.m_Settings.m_ContainerImage;

		if (fp_EnvironmentUsesAgentSocket(_Environment))
			Options.m_SocketDirectory = fp_GetEnvironmentAgentSocketDirectory(_Environment).m_SocketDirectory;

		return Options;
	}

	TCActor<CContainerActor> CAppManagerActor::CEnvironmentManager::fp_GetContainer(CEnvironment const &_Environment)
	{
		return fg_ConstructActor<CContainerActor>(fp_GetContainerOptions(_Environment));
	}

	void CAppManagerActor::CEnvironmentManager::f_CreateContainerSystems()
	{
#ifdef DPlatformFamily_macOS
		fp_CreateColimaSystem();

		if (CContainerRuntime::fs_ManagesAppleContainerSystem())
		{
			mp_AppleContainerSystem = fg_ConstructActor<CAppleContainerSystemActor>
				(
					CContainerRuntime::fs_AppleContainerAppRoot(mp_pThis->mp_State.m_RootDirectory)
					, mp_pThis->mp_Shutdown.f_Launcher()
				)
			;
		}
#endif
	}

	// Start the runtime managed by AppManager. For Colima, return a use the caller must keep while issuing runtime commands.
	TCFuture<CActorSubscription> CAppManagerActor::CEnvironmentManager::fp_EnsureContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch)
	{
		CContainerRuntime Runtime = f_GetContainerRuntime(*_pEnvironment);

		if (Runtime.m_bColimaSystem)
			co_return co_await fp_UseColimaSystem(_pEnvironment, _bRefuseDuringSettingsBatch);

#ifdef DPlatformFamily_macOS
		if (Runtime.m_bAppleContainerSystem)
		{
			// Do not prune an untagged image if an environment names it by digest. The runtime cannot distinguish that image from a
			// replaced tag.
			bool bImageWithDigest = false;
			for (auto &pEnvironment : m_Environments)
			{
				if (f_GetContainerRuntime(*pEnvironment).m_bAppleContainerSystem && pEnvironment->m_Settings.m_ContainerImage.f_Find("@") >= 0)
					bImageWithDigest = true;
			}

			co_await mp_AppleContainerSystem(&CAppleContainerSystemActor::f_EnsureStarted, !bImageWithDigest);
		}
#endif

		co_return {};
	}

	bool CAppManagerActor::CEnvironmentManager::fp_HasRecordedContainer(CEnvironment const &_Environment)
	{
		return _Environment.m_Settings.f_Traits().m_bHasContainer && !_Environment.m_InstanceState.m_ContainerFingerprint.f_IsEmpty();
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (fp_HasRecordedContainer(*_pEnvironment))
			co_await fp_GetContainer(*_pEnvironment)(&CContainerActor::f_Stop);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_KillEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (fp_HasRecordedContainer(*_pEnvironment))
			co_await fp_GetContainer(*_pEnvironment)(&CContainerActor::f_Kill);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_RemoveEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (fp_HasRecordedContainer(*_pEnvironment))
			co_await fp_GetContainer(*_pEnvironment)(&CContainerActor::f_RemoveNamed, f_GetContainerName(*_pEnvironment));

		co_return {};
	}

	TCFuture<bool> CAppManagerActor::CEnvironmentManager::fp_EnvironmentDataVolumeExists(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_Settings.f_Traits().m_bHasContainer)
			co_return false;

		CContainerDataOptions Options = fp_GetContainerDataOptions(*_pEnvironment);

		CActorSubscription ContainerSystemUse;
		if (Options.m_Storage == EContainerDataStorage::mc_NamedVolume)
			ContainerSystemUse = co_await (fp_EnsureContainerSystem(_pEnvironment) % "Failed to start the container system");

		auto Data = fg_ConstructActor<CContainerDataActor>(fg_Move(Options));

		co_return co_await Data(&CContainerDataActor::f_ExistsInRuntime);
	}

	// Delete data through the runtime when required. Save the deletion state so an interrupted removal keeps starts blocked. The caller
	// removes the remaining host storage.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_RemoveEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto Data = fg_ConstructActor<CContainerDataActor>(fp_GetContainerDataOptions(*_pEnvironment));

		auto HasData = co_await Data(&CContainerDataActor::f_PrepareDelete).f_Wrap();

		if (fp_RefusesDataDeletion())
		{
			if (!HasData)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Failed to prepare the deletion of the data of environment '{}' at shutdown: {}"
						, _pEnvironment->m_Name
						, HasData.f_GetExceptionStr()
					)
				;
			}

			co_return {};
		}

		if (!HasData)
			co_return HasData.f_GetException();

		if (!*HasData)
			co_return {};

		co_await fp_RunEnvironmentDataDeletion
			(
				_pEnvironment
				, [this, Data]
				{
					return fp_DeleteContainerData(Data);
				}
			)
		;

		co_return {};
	}

	// Keep a missing-volume match distinct from a successful delete. During shutdown, an interrupted removal can already have deleted the volume.
	TCFuture<bool> CAppManagerActor::CEnvironmentManager::fp_DeleteContainerData(TCActor<CContainerDataActor> _Data)
	{
		EContainerDataDeletion Deletion = co_await _Data(&CContainerDataActor::f_Delete);

		co_return Deletion == EContainerDataDeletion::mc_Deleted || (Deletion == EContainerDataDeletion::mc_ReportedMissing && fp_RefusesDataDeletion());
	}

	bool CAppManagerActor::CEnvironmentManager::fp_RefusesDataDeletion()
	{
		return mp_pThis->mp_State.m_bStoppingApp || mp_pThis->mp_Shutdown.f_RefusesLaunches();
	}
}
