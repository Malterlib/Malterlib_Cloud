// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentContainer.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentLocal.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVM.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"

namespace NMib::NCloud::NAppManager
{
	CStr CAppManagerActor::CEnvironmentManager::f_GetEnvironmentVMBundleDirectory(CEnvironment const &_Environment)
	{
		CStr BaseDirectory = mp_pThis->mp_State.m_RootDirectory;
		if (auto pParentApplication = f_GetEnvironmentParentApplication(_Environment))
			BaseDirectory = pParentApplication->f_GetDirectory();

		return "{}/{}/{}"_f << BaseDirectory << mcp_pVMImagesDirectory << _Environment.m_Settings.m_VMImage;
	}

	CEnvironmentInstanceConfig CAppManagerActor::CEnvironmentManager::f_GetEnvironmentInstanceConfig(CEnvironment const &_Environment)
	{
		CEnvironmentInstanceConfig Config;
		Config.m_Name = _Environment.m_Name;
		Config.m_Settings = _Environment.m_Settings;
		Config.m_State = _Environment.m_InstanceState;
		Config.m_StorageDirectory = f_GetEnvironmentStorageDirectory(_Environment);

		if (_Environment.m_Settings.f_Traits().m_bHasMachineBundle)
		{
			Config.m_AgentSocketPath = fp_GetEnvironmentAgentSocketPath(_Environment);
			Config.m_VMBundleDirectory = f_GetEnvironmentVMBundleDirectory(_Environment);
		}

		return Config;
	}

	// Start the instance on its own actor and wait for its agent to connect. Retain the container runtime lease through the caller's
	// startup cleanup. If another operation aborts a launched instance, that operation handles teardown.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StartEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CActorSubscription> _pContainerSystemUse)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		_pEnvironment->f_SetStatus("Starting", CAppManagerInterface::EStatusSeverity_Warning);

		// Request a stop of the tracked instance before deploying new agent files.
		co_await fp_StopEnvironmentInstance(_pEnvironment, false);

		auto PrepareResult = co_await fp_PrepareEnvironmentInstance(_pEnvironment, _pContainerSystemUse).f_Wrap();
		if (!PrepareResult)
		{
			// Another error at the moment of the abort counts as the abort. The callers get the error in either case.
			bool bAborted = fp_CheckEnvironmentStartAborted(*_pEnvironment) || _pEnvironment->m_bInstanceStartAborted;
			if (!bAborted)
				_pEnvironment->f_SetStatus(PrepareResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
			else if (!fp_CheckEnvironmentStartAborted(*_pEnvironment))
				_pEnvironment->f_SetStatus("Stopped", CAppManagerInterface::EStatusSeverity_Warning); // The stop that aborted this start can have been superseded

			co_await fp_DestroyEnvironmentActor(_pEnvironment);

			// An automatic start is skipped while this start is still cleaning up, so begin the delay after the cleanup
			if (!bAborted)
			{
				++_pEnvironment->m_nAutoStartDelays;
				_pEnvironment->m_bLastStartFailed = true;
				fp_EndAutoStartDelayLater(_pEnvironment);
			}

			co_return PrepareResult.f_GetException();
		}

		auto LaunchResult = co_await fp_LaunchEnvironmentInstance(_pEnvironment).f_Wrap();

		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
		{
			if (!LaunchResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The aborted start of environment '{}' ended with: {}", _pEnvironment->m_Name, LaunchResult.f_GetExceptionStr());

			co_return pException;
		}

		if (!LaunchResult)
		{
			_pEnvironment->f_SetStatus(LaunchResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
			fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its start failed");

			co_return LaunchResult.f_GetException();
		}

		if (auto pException = fp_CheckEnvironmentStartStillConnected(_pEnvironment))
			co_return pException;

		co_return {};
	}

	CExceptionPointer CAppManagerActor::CEnvironmentManager::fp_CheckVMImageCreated(CEnvironment const &_Environment)
	{
		if (!_Environment.m_Settings.f_Traits().m_bHasMachineBundle)
			return {};

		CStr BundleDirectory = f_GetEnvironmentVMBundleDirectory(_Environment);
		if (!m_CreatingVMImageBundles.f_FindEqual(BundleDirectory.f_LowerCase()))
			return {};

		return DMibErrorInstance("Cannot start environment '{}': VM image bundle '{}' is being created"_f << _Environment.m_Name << BundleDirectory);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_CreateEnvironmentDataDisks(TCSharedPointer<CEnvironment> _pEnvironment)
	{
#ifdef DPlatformFamily_macOS
		if (!_pEnvironment->m_Settings.f_Traits().m_bHasMachineBundle)
			co_return {};

		// The size of the disk stays, so create it only when the VM can start
		if (!NVirtualization::fg_IsVirtualizationBackendAvailable(NVirtualization::EVirtualizationBackend_Default))
			co_return {};

		{
			auto BlockingActorCheckout = fg_BlockingActor();
			bool bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory = f_GetEnvironmentVMBundleDirectory(*_pEnvironment)]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
			if (!bBundleExists)
				co_return {};
		}

		for (auto &DataDisk : fg_BuildEnvironmentVMConfig(f_GetEnvironmentInstanceConfig(*_pEnvironment)).m_DataDisks)
		{
			co_await fg_CreateEnvironmentVMDataDisk
				(
					mp_pThis->mp_Shutdown.f_Launcher()
					, DataDisk.m_ImagePath
					, DataDisk.m_SizeGB
					, g_ActorFunctor / [this, _pEnvironment]() -> TCFuture<void>
					{
						if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
							co_return pException;
						if (_pEnvironment->m_bInstanceStartAborted)
							co_return DMibErrorInstance("The start of environment '{}' was aborted"_f << _pEnvironment->m_Name);

						co_return {};
					}
				)
			;
		}
#endif

		co_return {};
	}

	TCFuture<CPreparedEnvironment> CAppManagerActor::CEnvironmentManager::fp_PrepareEnvironmentActor(TCSharedPointer<CEnvironment> _pEnvironment, CEnvironmentAgentParams _Agent)
	{
		auto PrepareResult = co_await _pEnvironment->m_Actor(&CEnvironmentActor::f_Prepare, fg_Move(_Agent)).f_Wrap();

		// A bundle directory can appear before image creation finishes. Recheck the creation reservation after preparing the actor.
		if (auto pException = fp_CheckVMImageCreated(*_pEnvironment))
		{
			if (!PrepareResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Failed to prepare environment '{}': {}", _pEnvironment->m_Name, PrepareResult.f_GetExceptionStr());

			co_return pException;
		}

		co_return fg_Move(PrepareResult);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_PrepareEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CActorSubscription> _pContainerSystemUse)
	{
		auto CheckAborted = co_await fg_OnResume
			(
				[this, _pEnvironment]() -> CExceptionPointer
				{
					return fp_CheckEnvironmentStartAborted(*_pEnvironment);
				}
			)
		;

		CEnvironmentAgentParams Agent;
		Agent.m_Executable = co_await fp_InstallEnvironmentAgent(_pEnvironment);

		// Skip this reset for VMs because their agents can reuse an installed launch ID. Registration can still match a recorded agent host ID.
		if (!_pEnvironment->m_Settings.f_Traits().m_bAgentKeepsLaunchID)
			_pEnvironment->m_LaunchID = {};

		if (_pEnvironment->m_Settings.f_Traits().m_bHasContainer)
			*_pContainerSystemUse = co_await fp_EnsureContainerSystem(_pEnvironment);

		if (_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
		{
			Agent.m_Address = co_await (f_EnsureEnvironmentListen(_pEnvironment) % "Failed to add environment listen");

			CStr Error;
			Agent.m_HostName = fp_GetEnvironmentHostName(*_pEnvironment, Error);
			if (!Error.f_IsEmpty())
				co_return DMibErrorInstance(Error);
		}
		else
			Agent.m_Address = mp_pThis->mp_State.m_LocalAddress;

		if (auto pException = fp_CheckVMImageCreated(*_pEnvironment))
			co_return pException;

		// Snapshot the environment settings after preparing the runtime and listen. Both waits can overlap a settings change.
		fp_CreateEnvironmentActor(*_pEnvironment);

		CPreparedEnvironment Prepared = co_await fp_PrepareEnvironmentActor(_pEnvironment, fg_Move(Agent));

		// The size of the disk stays, so create it after everything that can be missing for a start was checked
		co_await f_CreateEnvironmentDataDisks(_pEnvironment);

		// Save the launch ID and ticket-request token before creating the container. A reused container retains its creation-time values.
		co_await fp_SaveEnvironmentInstanceState(_pEnvironment, fg_Move(Prepared.m_State));

		// After saving instance state, recheck encrypted storage and the currently configured extra mounts. Encryption close uses the
		// separately recorded launch mounts.
		{
			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!f_EnvironmentStorageReady(*_pEnvironment, Error, Severity) || !f_EnvironmentMountsReady(*_pEnvironment, Error, Severity))
				co_return DMibErrorInstance("Cannot start environment '{}': {}"_f << _pEnvironment->m_Name << Error);
		}

		_pEnvironment->m_LaunchID = Prepared.m_LaunchID;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_LaunchEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
			co_return pException;

		co_await _pEnvironment->m_Actor(&CEnvironmentActor::f_Launch);

		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
			co_return pException;

		if (_pEnvironment->f_IsStarted())
			co_return {};

		TCPromiseFuturePair<CEnvironmentAgentSetup> SetupResult;
		_pEnvironment->m_Actor(&CEnvironmentActor::f_SetupAgent) > fg_Move(SetupResult.m_Promise);
		auto Setup = co_await mp_pThis->mp_Shutdown.f_EndAtShutdown(fg_Move(SetupResult.m_Future)).f_Wrap();

		// A failed save or interrupted setup can still leave the agent running. A later start can repeat setup.
		if (Setup)
			co_await fp_SaveEnvironmentInstanceState(_pEnvironment, Setup->m_State).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save the agent setup of an environment");

		if (_pEnvironment->f_IsStarted())
		{
			if (!Setup)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "The agent of environment '{}' connected although its setup failed: {}"
						, _pEnvironment->m_Name
						, Setup.f_GetExceptionStr()
					)
				;
			}

			co_return {};
		}

		if (!Setup)
			co_return Setup.f_GetException();

		// Recheck abort before beginning the connection wait because an earlier cancellation only released waiters already registered.
		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
			co_return pException;

		co_return co_await fp_WaitForEnvironmentAgent(_pEnvironment, Setup->m_ConnectTimeout, Setup->m_ConnectTimeoutError);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _Timeout, CStr _TimeoutError)
	{
		if (!_pEnvironment->m_InstanceExitError.f_IsEmpty())
			co_return DMibErrorInstance("Agent failed to connect: {}"_f << _pEnvironment->m_InstanceExitError);

		auto Result = co_await _pEnvironment->m_OnAgentConnected.f_Insert().f_Future().f_Timeout(_Timeout, _TimeoutError).f_Wrap();

		if (Result || _pEnvironment->f_IsStarted())
			co_return {};

		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
			co_return pException;

		auto AgentLog = co_await _pEnvironment->m_Actor(&CEnvironmentActor::f_GetAgentLog).f_Wrap();

		if (!AgentLog)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to get the agent log of environment '{}': {}", _pEnvironment->m_Name, AgentLog.f_GetExceptionStr());
		else if (!_pEnvironment->f_IsStarted() && !AgentLog->f_IsEmpty())
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "The agent for environment '{}' did not connect; guest agent log:\n{}", _pEnvironment->m_Name, *AgentLog);

		// Recheck connection after fetching the log because an agent can register during that read.
		if (_pEnvironment->f_IsStarted())
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The agent of environment '{}' connected late: {}", _pEnvironment->m_Name, Result.f_GetExceptionStr());

			co_return {};
		}

		co_return DMibErrorInstance("Agent failed to connect: {}"_f << Result.f_GetExceptionStr());
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, bool _bGuestShutsDown)
	{
		if (!_pEnvironment->m_Actor)
			co_return {};

		co_await fg_TempCopy(_pEnvironment->m_Actor)(&CEnvironmentActor::f_StopInstance, _bGuestShutsDown).f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the instance of an environment")
		;

		co_await fp_DestroyEnvironmentActor(_pEnvironment);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_DestroyEnvironmentActor(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_Actor)
			co_await fg_Move(_pEnvironment->m_Actor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the actor of an environment");

		co_return {};
	}

	void CAppManagerActor::CEnvironmentManager::fp_CreateEnvironmentActor(CEnvironment &_Environment)
	{
		++_Environment.m_iInstance;
		_Environment.m_InstanceExitError.f_Clear();

		CEnvironmentActorOptions Options;
		Options.m_Config = f_GetEnvironmentInstanceConfig(_Environment);
		Options.m_Events = fp_GetEnvironmentActorEvents(_Environment);
		Options.m_RootDirectory = mp_pThis->mp_State.m_RootDirectory;
		Options.m_TrustManager = mp_pThis->mp_State.m_TrustManager;
		Options.m_bLogLaunchesToStdErr = mp_pThis->mp_bLogLaunchesToStdErr;
		Options.m_bVMWindow = m_bVMWindow;

		if (_Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_VM)
			_Environment.m_Actor = fg_ConstructActor<CVMEnvironmentActor>(fg_Move(Options));
		else if (_Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container)
			_Environment.m_Actor = fg_ConstructActor<CContainerEnvironmentActor>(fg_Move(Options), fp_GetContainerEnvironmentOptions(_Environment));
		else
			_Environment.m_Actor = fg_ConstructActor<CLocalEnvironmentActor>(fg_Move(Options));
	}

	// Match events by environment name and instance number so an earlier instance cannot change the current one.
	CEnvironmentActorEvents CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentActorEvents(CEnvironment const &_Environment)
	{
		auto fFindEnvironment = [this, Name = _Environment.m_Name, iInstance = _Environment.m_iInstance]() -> TCSharedPointer<CEnvironment>
			{
				auto *pEnvironment = m_Environments.f_FindEqual(Name);
				if (!pEnvironment || !(*pEnvironment)->m_Actor || (*pEnvironment)->m_iInstance != iInstance)
					return nullptr;

				return *pEnvironment;
			}
		;

		CEnvironmentActorEvents Events;
		Events.m_fOnStatus = g_ActorFunctorWeak / [fFindEnvironment, Name = _Environment.m_Name](CStr _Status, CAppManagerInterface::EStatusSeverity _Severity) -> TCFuture<void>
			{
				// Preserve the newer status from agent registration or a stop that began while the start waited.
				auto pEnvironment = fFindEnvironment();
				if (pEnvironment && !pEnvironment->f_IsStarted() && !pEnvironment->m_bStopping)
					pEnvironment->f_SetStatus(_Status, _Severity);
				else if (_Severity == CAppManagerInterface::EStatusSeverity_Error)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Late error of environment '{}': {}", Name, _Status);

				co_return {};
			}
		;
		Events.m_fOnAgentHostID = g_ActorFunctorWeak / [fFindEnvironment](CStr _HostID) -> TCFuture<void>
			{
				auto pEnvironment = fFindEnvironment();
				if (!pEnvironment)
					co_return DMibErrorInstance("The environment has stopped");

				pEnvironment->m_AgentHostID = _HostID;

				co_return {};
			}
		;
		Events.m_fOnExited = g_ActorFunctorWeak / [this, fFindEnvironment](CStr _Error) -> TCFuture<void>
			{
				if (auto pEnvironment = fFindEnvironment())
					fp_OnEnvironmentInstanceExited(pEnvironment, _Error);

				co_return {};
			}
		;

		return Events;
	}

	void CAppManagerActor::CEnvironmentManager::fp_OnEnvironmentInstanceExited(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error)
	{
		_pEnvironment->m_InstanceExitError = _Error;

		if (!_pEnvironment->m_bStopping)
			_pEnvironment->f_SetStatus(_Error, CAppManagerInterface::EStatusSeverity_Error);

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetException(DMibErrorInstance(_Error));

		f_OnEnvironmentAgentDisconnected(_pEnvironment);
	}

	// If the save fails, restore the previous instance state on the environment object unless it has changed again. A later database
	// save can still persist the values written to the database buffer.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_SaveEnvironmentInstanceState(TCSharedPointer<CEnvironment> _pEnvironment, CEnvironmentInstanceState _State)
	{
		if (_pEnvironment->m_InstanceState == _State)
			co_return {};

		CEnvironmentInstanceState PreviousState = _pEnvironment->m_InstanceState;
		_pEnvironment->m_InstanceState = _State;

		auto Result = co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap();
		if (Result)
			co_return {};

		if (_pEnvironment->m_InstanceState == _State)
			_pEnvironment->m_InstanceState = fg_Move(PreviousState);

		co_return DMibErrorInstance("Failed to save the state of environment '{}': {}"_f << _pEnvironment->m_Name << Result.f_GetExceptionStr());
	}
}
