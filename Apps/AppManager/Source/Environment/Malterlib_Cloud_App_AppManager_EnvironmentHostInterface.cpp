// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/LogError>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	// Tie the agent registration to the returned subscription. Cleanup from an older registration cannot clear a newer interface.
	auto CAppManagerActor::CAppManagerEnvironmentHostInterfaceImplementation::f_RegisterEnvironmentAgent
		(
			CStr _LaunchID
			, NConcurrency::TCDistributedActorInterfaceWithID<CAppManagerEnvironmentInterface> _Interface
		)
		-> TCFuture<NConcurrency::TCActorSubscriptionWithID<>>
	{
		auto pThis = m_pThis;

		CCallingHostInfo CallingHostInfo = fg_GetCallingHostInfo();
		auto HostID = CallingHostInfo.f_GetRealHostID();

		TCSharedPointer<CEnvironment> pEnvironment;
		for (auto &pCandidate : pThis->mp_pEnvironmentManager->m_Environments)
		{
			bool bMatch = !pCandidate->m_LaunchID.f_IsEmpty() && pCandidate->m_LaunchID == _LaunchID;
			if (!bMatch)
				bMatch = !pCandidate->m_AgentHostID.f_IsEmpty() && pCandidate->m_AgentHostID == HostID;

			if (bMatch)
			{
				pEnvironment = pCandidate;
				break;
			}
		}

		if (!pEnvironment)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Unassociated environment agent tried to register: {}", CallingHostInfo.f_GetHostInfo().f_GetDesc());
			co_return DErrorInstance("Environment agent not associated with your host");
		}

		// The agent tries again. Leave the state of the current registration alone, so that its end is still noticed.
		if (pEnvironment->m_bDeleted || pEnvironment->m_bStopping || pEnvironment->m_bForceStopped)
			co_return DMibErrorInstance("Environment '{}' is stopping"_f << pEnvironment->m_Name);

		pEnvironment->m_AgentHostID = HostID;

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Environment agent interface for '{}' registered from host '{}'"
				, pEnvironment->m_Name
				, CallingHostInfo.f_GetHostInfo().f_GetDesc()
			)
		;

		auto AssignSequence = ++pEnvironment->m_AgentInterfaceAssignSequence;

		co_await pThis->mp_pEnvironmentManager->f_OnEnvironmentAgentConnected(pEnvironment, fg_Move(_Interface));

		co_return g_ActorSubscription / [pThis, pEnvironment, AssignSequence]() -> TCFuture<void>
			{
				if (pEnvironment->m_bDeleted || AssignSequence != pEnvironment->m_AgentInterfaceAssignSequence)
					co_return {};

				// A stop in progress finishes the teardown, but can wait for replies of the agent
				if (pEnvironment->m_bStopping)
				{
					pThis->mp_pEnvironmentManager->f_OnEnvironmentAgentLost(pEnvironment, "Environment '{}' agent disconnected"_f << pEnvironment->m_Name);
					co_return {};
				}

				pThis->mp_pEnvironmentManager->f_OnEnvironmentAgentDisconnected(pEnvironment);

				co_return {};
			}
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerEnvironmentHostInterfaceImplementation::f_ReportApplicationState(CAppManagerEnvironmentInterface::CApplicationStateChange _Change)
	{
		auto pThis = m_pThis;

		CCallingHostInfo CallingHostInfo = fg_GetCallingHostInfo();

		auto pEnvironment = pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(CallingHostInfo.f_GetRealHostID());
		if (!pEnvironment)
			co_return DErrorInstance("Environment agent not associated with your host");

		_Change.m_Status = fg_AppManager_SanitizeGuestError(_Change.m_Status, 16 * 1024);
		pThis->mp_pEnvironmentManager->f_OnEnvironmentApplicationStateChange(pEnvironment, _Change);

		co_return {};
	}

	// Require the ticket request to come from the agent assigned to the application's launch.
	TCFuture<CStr> CAppManagerActor::CAppManagerEnvironmentHostInterfaceImplementation::f_RequestApplicationConnectionTicket(CStr _LaunchID)
	{
		auto pThis = m_pThis;

		CCallingHostInfo CallingHostInfo = fg_GetCallingHostInfo();

		auto pEnvironment = pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(CallingHostInfo.f_GetRealHostID());
		if (!pEnvironment)
			co_return DErrorInstance("Environment agent not associated with your host");

		if (_LaunchID.f_IsEmpty())
			co_return DErrorInstance("Specify a launch ID when requesting an application connection ticket");

		auto pApplication = pThis->fp_ApplicationFromLaunchID(_LaunchID);
		if (!pApplication || pApplication->m_pLaunchedEnvironment != pEnvironment)
			co_return DErrorInstance("No application in this environment matches the requested launch ID");

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (pApplication->m_bDeleted)
						return DErrorInstance("Application deleted");

					if (pApplication->m_pLaunchedEnvironment != pEnvironment || pApplication->m_LaunchID != _LaunchID)
						return DErrorInstance("The application stopped while its connection ticket was requested");

					return {};
				}
			)
		;

		auto Address = co_await pThis->mp_pEnvironmentManager->f_EnsureEnvironmentListen(pEnvironment);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Generating connection ticket for '{}' in environment '{}'", pApplication->m_Name, pEnvironment->m_Name);

		CStr NotificationID = NCryptography::fg_RandomID();

		auto Ticket = co_await pThis->mp_State.m_TrustManager
			(
				&CDistributedActorTrustManager::f_GenerateConnectionTicket
				, Address
				, g_ActorFunctor
				(
					g_ActorSubscription / [NotificationID, pApplication]
					{
						if (pApplication->m_EnvironmentTicketID == NotificationID)
						{
							pApplication->m_EnvironmentTicketID.f_Clear();
							pApplication->m_EnvironmentTicketSubscription = {};
						}
					}
				)
				/ [pThis, NotificationID, pApplication, pEnvironment, _LaunchID](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _CertificateRequest) -> TCFuture<void>
				{
					if (pApplication->m_EnvironmentTicketID == NotificationID)
					{
						pApplication->m_EnvironmentTicketID.f_Clear();
						pApplication->m_EnvironmentTicketSubscription = {};
					}

					if (pApplication->m_bDeleted)
						co_return DMibErrorInstance("Application deleted");

					if (pApplication->m_pLaunchedEnvironment != pEnvironment || pApplication->m_LaunchID != _LaunchID)
						co_return DMibErrorInstance("The connection ticket belongs to a launch that has ended");

					if (pApplication->m_AssociatedHostID != _HostID)
					{
						pApplication->m_AssociatedHostID = _HostID;
						pThis->mp_pRebootPrevention->f_UpdateApplicationFlags(pApplication->m_Name);
						pThis->fp_SendAppChange_AddedOrChanged(*pApplication);
					}

					auto Result = co_await pThis->fp_UpdateApplicationJson(pApplication).f_Wrap();

					if (!Result)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Info
								, "Failed to update application JSON when granting connection ticket for '{}': {}"
								, pApplication->m_Name
								, Result.f_GetExceptionStr()
							)
						;
						co_return DMibErrorInstance("Failed to save application state. See the AppManager log.");
					}

					co_return {};
				}
				, nullptr
			)
		;

		pApplication->m_EnvironmentTicketID = NotificationID;
		pApplication->m_EnvironmentTicketSubscription = fg_Move(Ticket.m_NotificationsSubscription);

		co_return Ticket.m_Ticket.f_ToStringTicket();
	}

	// Hold reboot prevention while the connected agent reports an admitted update. Limit the deferral for container and VM guests.
	TCFuture<void> CAppManagerActor::CAppManagerEnvironmentHostInterfaceImplementation::f_ReportEnvironmentUpdateState(bool _bUpdating, CStr _Description)
	{
		auto pThis = m_pThis;

		auto pEnvironment = pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(fg_GetCallingHostInfo().f_GetRealHostID());
		if (!pEnvironment)
			co_return DErrorInstance("Environment agent not associated with your host");

		// An admission closure alone still permits package work while operations are in progress. A launch can need to install dependencies.
		if (_bUpdating && pEnvironment->m_AgentUpdateInProgress.f_IsEmpty())
		{
			bool bOperationsInProgress = pEnvironment->m_nPendingInstalls || pEnvironment->m_nPendingAgentConfigurations;
			for (auto &pApplication : pThis->mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment == pEnvironment->m_Name && pApplication->f_IsInProgress())
					bOperationsInProgress = true;
			}

			if
			(
				pEnvironment->m_bStopping
				|| pEnvironment->m_bStartAbortRequested
				|| pEnvironment->f_GuestWorkClosed()
				|| pThis->mp_bRebooting
				|| pThis->mp_State.m_bStoppingApp
				|| (pEnvironment->m_nUpdateAdmissionClosed && !bOperationsInProgress)
			)
			{
				co_return DErrorInstance("The environment is stopping");
			}
		}

		CStr Description = fg_AppManager_SanitizeGuestText(_Description, 256);
		CStr PreviousState = pEnvironment->m_AgentUpdateInProgress;
		if (_bUpdating)
			pEnvironment->f_SetAgentUpdateInProgress(Description.f_IsEmpty() ? CStr("Installing updates") : fg_Move(Description));
		else
			pEnvironment->f_SetAgentUpdateInProgress({});

		if (pEnvironment->m_AgentUpdateInProgress == PreviousState)
			co_return {};

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Environment '{}' update state: {}"
				, pEnvironment->m_Name
				, _bUpdating ? pEnvironment->m_AgentUpdateInProgress : CStr("Finished")
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CAppManagerEnvironmentHostInterfaceImplementation::f_RequestEnvironmentRestart(CStr _Reason)
	{
		auto pThis = m_pThis;

		auto pEnvironment = pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(fg_GetCallingHostInfo().f_GetRealHostID());
		if (!pEnvironment)
			co_return DErrorInstance("Environment agent not associated with your host");

		// Check the current host setting on every request because the agent can still have an older configuration.
		if (!fg_AppManager_EnvironmentAgentAutomaticReboot(pEnvironment->m_Settings.f_Traits().m_bAgentPatchesOS, pThis->mp_State.m_ConfigDatabase.m_Data))
			co_return DErrorInstance("Automatic restarts are not enabled for this environment");

		if (!pEnvironment->m_RestartWhenIdlePending || *pEnvironment->m_RestartWhenIdlePending != pEnvironment->m_nStops)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment '{}' requested a restart: {}", pEnvironment->m_Name, fg_AppManager_SanitizeGuestText(_Reason, 256));

		// Reply without waiting for the restart, which could close the agent's connection.
		fg_CallSafe
			(
				TCFunctionMovable<TCFuture<void> ()>
				(
					[pThis, pEnvironment]() -> TCFuture<void>
					{
						co_return co_await pThis->mp_pEnvironmentManager->f_RestartEnvironmentWhenIdle(pEnvironment);
					}
				)
			)
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart environment after agent request")
		;

		co_return {};
	}
}
