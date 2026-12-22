// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentLocal.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironmentInstanceConfig CAppManagerActor::CEnvironmentManager::f_GetEnvironmentInstanceConfig(CEnvironment const &_Environment)
	{
		CEnvironmentInstanceConfig Config;
		Config.m_Name = _Environment.m_Name;
		Config.m_StorageDirectory = f_GetEnvironmentStorageDirectory(_Environment);

		return Config;
	}

	// Starts the environment in an actor of its own, and returns once its agent is connected. An aborted start leaves an instance that it launched to
	// the stop, removal or shutdown that aborted it.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StartEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto CheckDestroy = co_await mp_pThis->f_CheckDestroyedOnResume();

		_pEnvironment->f_SetStatus("Starting", CAppManagerInterface::EStatusSeverity_Warning);

		// Request a stop of the tracked instance before deploying new agent files.
		co_await fp_StopEnvironmentInstance(_pEnvironment);

		auto PrepareResult = co_await fp_PrepareEnvironmentInstance(_pEnvironment).f_Wrap();
		if (!PrepareResult)
		{
			bool bAborted = !!fp_CheckEnvironmentStartAborted(*_pEnvironment);
			if (!bAborted)
				_pEnvironment->f_SetStatus(PrepareResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

			co_await fp_DestroyEnvironmentActor(_pEnvironment);

			// An automatic start is skipped while this start is still cleaning up, so begin the delay after the cleanup
			if (!bAborted)
			{
				++_pEnvironment->m_nAutoStartDelays;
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

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_PrepareEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment)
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

		Agent.m_Address = mp_pThis->mp_State.m_LocalAddress;

		// Snapshot the environment settings after the waits above. They can overlap a settings change.
		fp_CreateEnvironmentActor(*_pEnvironment);

		CPreparedEnvironment Prepared = co_await _pEnvironment->m_Actor(&CEnvironmentActor::f_Prepare, fg_Move(Agent));

		// Recheck encrypted storage because its close can begin while the instance is prepared.
		{
			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!f_EnvironmentStorageReady(*_pEnvironment, Error, Severity))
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

		co_return co_await fp_WaitForEnvironmentAgent(_pEnvironment);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_WaitForEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_InstanceExitError.f_IsEmpty())
			co_return DMibErrorInstance("Agent failed to connect: {}"_f << _pEnvironment->m_InstanceExitError);

		auto Result = co_await _pEnvironment->m_OnAgentConnected.f_Insert().f_Future().f_Timeout(120.0, "Timed out waiting for the environment agent to connect").f_Wrap();

		if (Result || _pEnvironment->f_IsStarted())
			co_return {};

		if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
			co_return pException;

		co_return DMibErrorInstance("Agent failed to connect: {}"_f << Result.f_GetExceptionStr());
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_StopEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_Actor)
			co_return {};

		co_await fg_TempCopy(_pEnvironment->m_Actor)(&CEnvironmentActor::f_StopInstance).f_Wrap()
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
}
