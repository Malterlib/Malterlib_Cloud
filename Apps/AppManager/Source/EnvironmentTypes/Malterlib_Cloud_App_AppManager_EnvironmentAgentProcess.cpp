// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentProcess.h"

namespace NMib::NCloud::NAppManager
{
	CEnvironmentAgentProcess::CEnvironmentAgentProcess(CEnvironmentActorOptions const &_Options)
		: mp_Options(_Options)
	{
	}

	TCFuture<void> CEnvironmentAgentProcess::f_Launch(CLaunch _Launch, NWeb::NHTTP::CUrl _AgentAddress)
	{
		CProcessLaunchActor::CLaunch Launch = _Launch.m_Params;
		Launch.m_Params.m_bMergeEnvironment = true;
		Launch.m_Params.m_bCreateNewProcessGroup = true;
		Launch.m_Params.m_bShowLaunched = false;
		Launch.m_Params.m_fOnStateChange = [this](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
			{
				fp_OnStateChange(_State);
			}
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
		if (mp_Options.m_bLogLaunchesToStdErr)
			Launch.m_ToLog |= CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;
		Launch.m_LogName = "Environment/{}/Agent"_f << mp_Options.m_Config.m_Name;

		mp_bFinished = false;
		mp_Launch = fg_ConstructActor<CDistributedAppInterfaceLaunchActor>
			(
				_AgentAddress
				, mp_Options.m_TrustManager
				, g_ActorFunctor / [this](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _Certificate) -> TCFuture<void>
				{
					co_return co_await mp_Options.m_Events.m_fOnAgentHostID(_HostID);
				}
				, g_ActorFunctor / [this](CStr _Error) -> TCFuture<void>
				{
					co_return co_await mp_Options.m_Events.m_fOnStatus
						(
							"Agent failed to start: {}"_f << fg_AppManager_SanitizeGuestError(_Error, 16 * 1024)
							, CAppManagerInterface::EStatusSeverity_Error
						)
					;
				}
				, "Environment/{}"_f << mp_Options.m_Config.m_Name
				, _Launch.m_LaunchID
				, false
			)
		;

		auto Subscription = co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_Launch, Launch, fg_CurrentActor()).f_Wrap();
		if (!Subscription)
		{
			if (mp_Launch)
				co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent launch");

			co_return DMibErrorInstance("Failed to launch agent: {}"_f << Subscription.f_GetExceptionStr());
		}

		mp_LaunchSubscription = fg_Move(*Subscription);

		co_return {};
	}

	TCFuture<void> CEnvironmentAgentProcess::f_Stop()
	{
		if (!mp_Launch)
			co_return {};

		if (!mp_bFinished)
		{
			co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_StopProcess).f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop the agent for environment '{}'"_f << mp_Options.m_Config.m_Name)
			;
		}

		co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent launch");
		mp_LaunchSubscription.f_Clear();

		co_return {};
	}

	TCFuture<void> CEnvironmentAgentProcess::f_TerminateProcessTree()
	{
		if (!mp_Launch)
			co_return {};

		co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_TerminateProcessTree);

		co_return {};
	}

	// Request process-tree termination before destroying the launcher. Shutdown callers bound their own wait for teardown.
	TCFuture<void> CEnvironmentAgentProcess::f_Destroy()
	{
		mp_LaunchSubscription.f_Clear();

		if (!mp_Launch)
			co_return {};

		co_await f_TerminateProcessTree().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to terminate the process tree of an environment agent");

		if (mp_Launch)
			co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy environment agent launch");

		co_return {};
	}

	void CEnvironmentAgentProcess::fp_OnStateChange(CProcessLaunchStateChangeVariant const &_State)
	{
		CStr Error;
		switch (_State.f_GetTypeID())
		{
		case NProcess::EProcessLaunchState_Launched: return;
		case NProcess::EProcessLaunchState_LaunchFailed: Error = "Failed to start the environment launch process: {}"_f << _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>(); break;
		case NProcess::EProcessLaunchState_Exited: Error = "Agent exited with {}"_f << _State.f_Get<NProcess::EProcessLaunchState_Exited>(); break;
		}

		mp_Options.m_Events.m_fOnExited(Error) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to report the exit of an environment agent");

		mp_bFinished = true;
	}
}
