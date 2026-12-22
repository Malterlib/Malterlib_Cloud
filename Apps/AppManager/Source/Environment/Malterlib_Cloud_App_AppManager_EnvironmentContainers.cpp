// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CContainerRuntime CAppManagerActor::CEnvironmentManager::f_GetContainerRuntime()
	{
		return CContainerRuntime(mp_pThis->mp_State.m_RootDirectory);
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
		Options.m_Runtime = f_GetContainerRuntime();
		Options.m_EnvironmentName = _Environment.m_Name;
		Options.m_ContainerName = f_GetContainerName(_Environment);
		Options.m_Owner = "{}:{}"_f << mp_pThis->mp_State.m_RootDirectory << _Environment.m_Name;
		Options.m_Image = _Environment.m_Settings.m_ContainerImage;
		Options.m_Launcher = mp_pThis->mp_Shutdown.f_Launcher();

		return Options;
	}

	CContainerDataOptions CAppManagerActor::CEnvironmentManager::fp_GetContainerDataOptions(CEnvironment const &_Environment)
	{
		CStr TransformedName = mp_pThis->mp_pUniqueUserGroup->f_TransformUserGroup(_Environment.m_Name);

		CContainerDataOptions Options;
		Options.m_Runtime = f_GetContainerRuntime();
		Options.m_EnvironmentName = _Environment.m_Name;
		Options.m_CleanupContainerName = fg_AppManager_DataDeleteContainerName(TransformedName);
		Options.m_Owner = "{}:{}"_f << mp_pThis->mp_State.m_RootDirectory << _Environment.m_Name;
		Options.m_Image = _Environment.m_Settings.m_ContainerImage;
		Options.m_DataDirectory = fp_GetEnvironmentDataDirectory(_Environment);
		Options.m_Container = fp_GetContainer(_Environment);
		Options.m_Launcher = mp_pThis->mp_Shutdown.f_Launcher();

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

	// Returns true, since a deletion that doesn't fail has deleted data
	TCFuture<bool> CAppManagerActor::CEnvironmentManager::fp_DeleteContainerData(TCActor<CContainerDataActor> _Data)
	{
		co_await _Data(&CContainerDataActor::f_Delete);

		co_return true;
	}

	bool CAppManagerActor::CEnvironmentManager::fp_RefusesDataDeletion()
	{
		return mp_pThis->mp_State.m_bStoppingApp || mp_pThis->mp_Shutdown.f_RefusesLaunches();
	}
}
