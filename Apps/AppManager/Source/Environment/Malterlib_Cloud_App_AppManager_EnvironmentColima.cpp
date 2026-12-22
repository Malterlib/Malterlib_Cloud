// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	bool CAppManagerActor::CEnvironmentManager::f_UsesColimaSystem(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		return CContainerRuntime::fs_UsesColimaSystem(_pEnvironment->m_Settings);
	}

	void CAppManagerActor::CEnvironmentManager::fp_CreateColimaSystem()
	{
		CColimaSystemOptions Options;
		Options.m_AppRoot = CContainerRuntime::fs_ColimaAppRoot(mp_pThis->mp_State.m_RootDirectory);
		Options.m_Launcher = mp_pThis->mp_Shutdown.f_Launcher();

		// Run Colima under a dedicated account when AppManager is root because Lima refuses root. The account accesses host files backing
		// virtiofs shares on behalf of the VM.
		if (CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot)
		{
			Options.m_User = mp_pThis->mp_pUniqueUserGroup->f_GetUser("MalterlibColima");
			Options.m_Group = mp_pThis->mp_pUniqueUserGroup->f_GetGroup("MalterlibColima");
		}

		Options.m_fGetConfig = g_ActorFunctorWeak / [this]() -> TCFuture<CColimaConfig>
			{
				co_return fp_GetColimaConfig();
			}
		;

		Options.m_fStopEnvironments = g_ActorFunctorWeak / [this](bool _bRunning) -> TCFuture<CActorSubscription>
			{
				co_return co_await fp_StopColimaEnvironments(_bRunning);
			}
		;

		mp_ColimaSystem = fg_ConstructActor<CColimaSystemActor>(fg_Move(Options));
	}

	TCVector<CStr> CAppManagerActor::CEnvironmentManager::f_RunningColimaEnvironmentNames(CStr const &_ExcludeName)
	{
		TCVector<CStr> Names;
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_Name == _ExcludeName || !f_UsesColimaSystem(pEnvironment))
				continue;

			if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				Names.f_Insert(pEnvironment->m_Name);
		}

		return Names;
	}

	// Acquire the shared runtime using the current environment configuration. A removal uses the mounts of a running VM without applying
	// pending changes. A pull can be refused during a settings batch so it cannot restart the VM before the batch stops the environments.
	TCFuture<CActorSubscription> CAppManagerActor::CEnvironmentManager::fp_UseColimaSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch)
	{
		co_return co_await mp_ColimaSystem(&CColimaSystemActor::f_Use, fp_GetColimaConfig(), _pEnvironment->m_Name, _bRefuseDuringSettingsBatch);
	}

	COnScopeExitShared CAppManagerActor::CEnvironmentManager::f_BeginColimaSettingsBatch()
	{
		auto fSetBatch = [this](bool _bRunning)
			{
				mp_ColimaSystem(&CColimaSystemActor::f_SetSettingsBatch, _bRunning) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to tell the colima system about a settings batch");
			}
		;

		if (++m_nColimaSettingsBatches == 1)
			fSetBatch(true);

		return g_OnScopeExitShared / [this, fSetBatch]
			{
				if (--m_nColimaSettingsBatches)
					return;

				fSetBatch(false);

				if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
					mp_pThis->fp_UpdateApplicationDependencies();
			}
		;
	}

	CColimaConfig CAppManagerActor::CEnvironmentManager::fp_GetColimaConfig()
	{
		CColimaConfig Config;
		Config.m_Sizing = m_ColimaSizing;

		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_bRemoving)
				Config.m_RemovingEnvironments[pEnvironment->m_Name];

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || !f_UsesColimaSystem(pEnvironment))
				continue;

			CStr StorageError;
			CAppManagerInterface::EStatusSeverity StorageSeverity;
			if (!f_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
				continue;

			auto &Directories = Config.m_Environments.f_Insert(fp_GetColimaEnvironmentDirectories(*pEnvironment));

			if (!Config.m_Mounts.f_FindEqual(Directories.m_AgentDirectory))
				Config.m_Mounts[Directories.m_AgentDirectory] = false;
			Config.f_AddWritableMount(Directories.m_DataDirectory);
		}

		// Reject extra shares that overlap an agent directory. A writable parent or matching share would replace the read-only share,
		// and Colima rejects overlapping shares if both remain in the mount list.
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || !f_UsesColimaSystem(pEnvironment))
				continue;

			// Skip mounts backed by closed encryption. Their environments cannot start until that storage opens.
			CStr MountsError;
			CAppManagerInterface::EStatusSeverity MountsSeverity;
			if (!f_EnvironmentMountsReady(*pEnvironment, MountsError, MountsSeverity))
				continue;

			auto &ExtraMounts = pEnvironment->m_Settings.m_ContainerExtraMounts;
			for (auto &Mount : ExtraMounts)
			{
				CStr const &Path = ExtraMounts.fs_GetKey(Mount);
				bool bAllowed = true;
				for (auto &Directories : Config.m_Environments)
				{
					if (!fg_AppManager_PathsOverlap(Path, Directories.m_AgentDirectory))
						continue;

					bAllowed = false;
					Config.m_MountErrors[pEnvironment->m_Name] = "The extra mount '{}' overlaps the agent files of an environment in '{}'"_f << Path << Directories.m_AgentDirectory;
				}

				if (bAllowed)
					Config.f_AddWritableMount(Path);
			}
		}

		return Config;
	}

	CColimaEnvironmentDirectories CAppManagerActor::CEnvironmentManager::fp_GetColimaEnvironmentDirectories(CEnvironment const &_Environment)
	{
		CColimaEnvironmentDirectories Directories;
		Directories.m_StorageDirectory = f_GetEnvironmentStorageDirectory(_Environment);
		Directories.m_AgentDirectory = fp_GetEnvironmentAgentDirectory(_Environment);
		Directories.m_DataDirectory = fp_GetEnvironmentDataDirectory(_Environment);

		return Directories;
	}

	// The restoration subscription must exist before the stop pass so it also schedules restoration if a stop fails.
	TCFuture<CActorSubscription> CAppManagerActor::CEnvironmentManager::fp_StopColimaEnvironments(bool _bRunning)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		TCVector<TCSharedPointer<CEnvironment>> Environments;

		// Starts keep a runtime use until startup finishes. Do not stop a starting environment while restarting the VM, because its start
		// can be waiting for this restart. A surviving container can lose its agent during the restart and reconnect when its start
		// resumes.
		if (_bRunning)
		{
			for (auto &pEnvironment : m_Environments)
			{
				if (f_UsesColimaSystem(pEnvironment) && pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
					Environments.f_Insert(fg_TempCopy(pEnvironment));
			}
		}

		CActorSubscription RestartEnvironments = g_ActorSubscription / [this, Environments]
			{
				fp_RestartColimaEnvironments(Environments);
			}
		;

		// Share one guest deadline across the Colima stops. Keep file-apply admission closed after the cutoff so an install cannot start
		// applying files between idle waits or during the stop pass.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		for (auto &pEnvironment : Environments)
			pFileApplyClosure->f_AddEnvironment(pEnvironment);

		for (auto &pEnvironment : Environments)
		{
			auto UpdateAdmissionClosed = co_await fp_CloseUpdateAdmissionWhenIdle(pEnvironment, GuestDeferralsEnd, true, pFileApplyClosure);

			// Do not stop an environment again if it stopped while waiting for idle. Its next start can be waiting for the VM restart.
			if (pEnvironment->f_IsStarted())
				co_await fp_StopEnvironmentInternal(pEnvironment);
		}

		co_await fp_WaitForColimaEnvironmentStops();

		co_return fg_Move(RestartEnvironments);
	}

	// Wait for teardown before restarting the VM. Teardown can issue runtime commands without acquiring a runtime use.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForColimaEnvironmentStops()
	{
		while (true)
		{
			TCSharedPointer<CEnvironment> pStoppingEnvironment;
			for (auto &pEnvironment : m_Environments)
			{
				if (pEnvironment->m_bStopping && f_UsesColimaSystem(pEnvironment))
				{
					pStoppingEnvironment = pEnvironment;
					break;
				}
			}

			if (!pStoppingEnvironment)
				break;

			auto StopResult = co_await pStoppingEnvironment->m_OnStopFinished.f_Insert().f_Future().f_Wrap();
			if (!StopResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Warning
						, "Stop of environment '{}' before the colima start failed: {}"
						, pStoppingEnvironment->m_Name
						, StopResult.f_GetExceptionStr()
					)
				;
			}
		}

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::fp_RestartColimaEnvironments(TCVector<TCSharedPointer<CEnvironment>> const &_Environments)
	{
		if (mp_pThis->mp_Shutdown.f_IsShuttingDown())
			return;

		for (auto &pEnvironment : _Environments)
		{
			// Leave restoration to the operation that removed, replaced or reserved this environment for another restart.
			if
			(
				pEnvironment->m_bDeleted
				|| pEnvironment->m_bStoppedManually
				|| pEnvironment->m_bRemoving
				|| pEnvironment->m_bReplacingContainerAfterPull
				|| pEnvironment->m_bSettingsRestartPending
			)
			{
				continue;
			}

			f_EnsureEnvironmentStarted(pEnvironment) > [this, Name = pEnvironment->m_Name](TCAsyncResult<void> &&_Result)
				{
					if (!_Result)
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to start environment '{}' after the colima restart: {}", Name, _Result.f_GetExceptionStr());

					mp_pThis->fp_UpdateApplicationDependencies();
				}
			;
		}
	}
}
