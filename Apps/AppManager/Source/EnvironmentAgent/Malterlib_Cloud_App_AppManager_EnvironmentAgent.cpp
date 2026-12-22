// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentDeployment.h"

namespace NMib::NCloud::NAppManager
{
	CAppManagerActor::CEnvironmentAgentRole::CEnvironmentAgentRole(CAppManagerActor *_pThis, CAgentDeploymentSettings const &_Deployment)
		: mp_pThis(_pThis)
		, mp_HostID(_Deployment.m_EnvironmentHostID)
	{
	}

	void CAppManagerActor::CEnvironmentAgentRole::f_ForwardApplicationStateChange(CAppManagerEnvironmentInterface::CApplicationStateChange &&_Change)
	{
		if (!mp_HostActor)
			return;

		mp_HostActor.f_CallActor(&CAppManagerEnvironmentHostInterface::f_ReportApplicationState)(fg_Move(_Change))
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to report application state to environment host")
		;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_RegisterWithHost()
	{
		CStr EnvironmentHostID = mp_HostID;
		if (EnvironmentHostID.f_IsEmpty())
			co_return DMibErrorInstance("Deployment settings do not specify an environment host ID");

		// Pass the launch interface only to the registered host. Publishing it would expose agent process operations to other connected
		// hosts.
		mp_Interface.f_Construct(mp_pThis->mp_State.m_DistributionManager, mp_pThis);

		CStr LaunchID = mp_pThis->mp_Settings.m_InterfaceSettings.m_LaunchID;

		co_await mp_pThis->mp_State.m_TrustManager
			(
				&CDistributedActorTrustManager::f_AllowHostsForNamespace
				, CStr(CAppManagerEnvironmentHostInterface::mc_pDefaultNamespace)
				, fg_CreateSet(EnvironmentHostID)
				, EDistributedActorTrustManagerOrderingFlag_None
			)
		;

		mp_HostActors = co_await mp_pThis->mp_State.m_TrustManager->f_SubscribeTrustedActors<CAppManagerEnvironmentHostInterface>();

		co_await mp_HostActors.f_OnActor
			(
				g_ActorFunctor / [this, LaunchID](TCDistributedActor<CAppManagerEnvironmentHostInterface> _Host, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					mp_HostActor = _Host;

					// A reply can stay out for long, and must not hold up the next host
					fp_RegisterWithHost(_Host, LaunchID) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to register with the environment host");

					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _RemovedActor, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					if (mp_HostActor == _RemovedActor)
						mp_HostActor = nullptr;

					co_return {};
				}
				, "Malterlib/Cloud/AppManager"
				, "Failed to handle '{}' for environment host"
			)
		;

		co_return {};
	}

	// The host refuses a registration while it stops the environment. Try again, since a virtual machine in a window can survive the stop.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::fp_RegisterWithHost(TCDistributedActor<CAppManagerEnvironmentHostInterface> _Host, CStr _LaunchID)
	{
		if (!mp_Interface.m_Actor || mp_pThis->mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("Shutting down");

		NConcurrency::TCDistributedActorInterfaceWithID<CAppManagerEnvironmentInterface> InterfaceWithID
			(
				mp_Interface.m_Actor->f_ShareInterface<CAppManagerEnvironmentInterface>()
				, g_ActorSubscription / []
				{
				}
			)
		;

		// Without a timeout, since the host would take the end of a late registration that nobody keeps for the loss of the agent
		auto Registration = co_await _Host.f_CallActor(&CAppManagerEnvironmentHostInterface::f_RegisterEnvironmentAgent)(_LaunchID, fg_Move(InterfaceWithID)).f_Wrap();

		if (mp_HostActor != _Host || mp_pThis->mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("The environment host was replaced or the agent is shutting down");

		if (Registration)
		{
			mp_HostRegistration = fg_Move(*Registration);

			co_return {};
		}

		fg_OneshotTimer
			(
				10.0
				, [this, _Host, _LaunchID]() -> TCFuture<void>
				{
					if (mp_Interface.m_Actor && !mp_pThis->mp_State.m_bStoppingApp && mp_HostActor == _Host)
						fp_RegisterWithHost(_Host, _LaunchID) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to register with the environment host");

					co_return {};
				}
			)
		;

		co_return Registration.f_GetException();
	}

	TCFuture<CStr> CAppManagerActor::CEnvironmentAgentRole::f_RequestApplicationConnectionTicket(CStr _LaunchID)
	{
		if (!mp_HostActor)
			co_return DMibErrorInstance("No environment host connected");

		co_return co_await mp_HostActor.f_CallActor(&CAppManagerEnvironmentHostInterface::f_RequestApplicationConnectionTicket)(_LaunchID);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_DestroyHostConnection()
	{
		if (mp_HostRegistration)
			co_await fg_Exchange(mp_HostRegistration, nullptr)->f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy environment host registration");

		mp_HostActor = nullptr;

		co_await mp_Interface.f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy environment interface");
		co_await mp_HostActors.f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy environment host interface subscription");

		co_return {};
	}
}
