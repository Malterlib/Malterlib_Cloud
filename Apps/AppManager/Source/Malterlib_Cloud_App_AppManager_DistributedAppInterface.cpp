// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>
#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::fp_ApplicationFromHostID(CStr const &_HostID) -> TCSharedPointer<CApplication>
	{
		// An empty host ID would match applications that have never connected.
		if (_HostID.f_IsEmpty())
			return nullptr;

		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_AssociatedHostID == _HostID)
				return pApplication;
		}

		return nullptr;
	}

	auto CAppManagerActor::fp_ApplicationFromLaunchID(CStr const &_LaunchID) -> TCSharedPointer<CApplication>
	{
		// An empty launch ID would match applications that have never launched.
		if (_LaunchID.f_IsEmpty())
			return nullptr;

		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_LaunchID == _LaunchID)
				return pApplication;
		}

		return nullptr;
	}

	auto CAppManagerActor::CDistributedAppInterfaceServerImplementation::f_RegisterDistributedApp
		(
			NConcurrency::TCDistributedActorInterfaceWithID<CDistributedAppInterfaceClient> _ClientInterface
			, NConcurrency::TCDistributedActorInterfaceWithID<CDistributedActorTrustManagerInterface> _TrustInterface
			, CRegisterInfo _RegisterInfo
		)
		-> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>>
	{
		if (!_ClientInterface)
			co_return DMibErrorInstance("Invalid client interface");

		switch (_RegisterInfo.m_UpdateType)
		{
		case EDistributedAppUpdateType_Independent:
		case EDistributedAppUpdateType_OneAtATime:
		case EDistributedAppUpdateType_AllAtOnce:
			break;
		default: co_return DMibErrorInstance("Unknown update type in application registration");
		}

		auto pThis = m_pThis;
		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		CCallingHostInfo CallingHostInfo = NConcurrency::fg_GetCallingHostInfo();

		auto HostID = CallingHostInfo.f_GetRealHostID();

		TCSharedPointer<CApplication> pApplication;

		if (_RegisterInfo.m_LaunchID)
		{
			pApplication = pThis->fp_ApplicationFromLaunchID(*_RegisterInfo.m_LaunchID);

			// Require an environment application's registration to match its current host association once one exists. Ticket redemption
			// normally establishes the association. Retained guest installations can reconnect under the host ID saved in their trust
			// database.
			bool bBindsUnassociated
				= pApplication && pApplication->m_AssociatedHostID.f_IsEmpty() && !pThis->fp_ApplicationFromHostID(HostID) && !pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(HostID)
			;

			if (pApplication && !pApplication->m_Settings.m_LaunchEnvironment.f_IsEmpty() && pApplication->m_AssociatedHostID != HostID && !bBindsUnassociated)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Host '{}' registered with the launch ID of application '{}' in environment '{}' without its connection ticket"
						, CallingHostInfo.f_GetHostInfo().f_GetDesc()
						, pApplication->m_Name
						, pApplication->m_Settings.m_LaunchEnvironment
					)
				;
				co_return DErrorInstance("Application not associated with your host");
			}
		}

		if (!pApplication)
			pApplication = pThis->fp_ApplicationFromHostID(HostID);

		if (!pApplication)
		{
			if (auto Subscription = pThis->mp_pEnvironmentManager->f_RegisterAgentAppInterface(_ClientInterface, _RegisterInfo.m_LaunchID, CallingHostInfo))
				co_return fg_Move(Subscription);

			if (_RegisterInfo.m_LaunchID)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Application from an earlier launch registered: {}", CallingHostInfo.f_GetHostInfo().f_GetDesc());
				co_return DErrorInstance("Application not associated with your host");
			}

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Unassociated application registered: {}", CallingHostInfo.f_GetHostInfo().f_GetDesc());
			co_return DErrorInstance("Application not associated with your host");
		}

		auto &Application = *pApplication;

		Application.m_AppInterface = fg_Move(_ClientInterface);

		bool bApplicationJsonChanged = false;
		bool bHostIDChanged = false;

		if (Application.m_AssociatedHostID != HostID)
		{
			Application.m_AssociatedHostID = HostID;
			bApplicationJsonChanged = true;
			bHostIDChanged = true;

			// Use the new host's sensor counts as soon as the association changes, without waiting for another reading.
			pThis->mp_pRebootPrevention->f_UpdateApplicationFlags(Application.m_Name);
		}

		if (!Application.m_RegisterInfo.f_IsSameIgnoringLaunchID(_RegisterInfo))
		{
			bool bUpdateTypeChanged = _RegisterInfo.m_UpdateType != Application.m_RegisterInfo.m_UpdateType;
			Application.m_RegisterInfo = _RegisterInfo;
			if (bUpdateTypeChanged)
				pThis->fp_OnAppUpdateInfoChange(pApplication);
			bApplicationJsonChanged = true;

			if (pThis->fp_ApplicationCountsTowardHostLimits(Application))
				pThis->fp_UpdateLimits();
		}

		if (bHostIDChanged)
			pThis->fp_SendAppChange_AddedOrChanged(*pApplication);

		if (bApplicationJsonChanged)
			pThis->fp_UpdateApplicationJson(pApplication) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to update application JSON");

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Application '{}' registered from host '{}' and uses update type '{}'"
				, Application.m_Name
				, CallingHostInfo.f_GetHostInfo().f_GetDesc()
				, fsp_UpdateTypeToStr(_RegisterInfo.m_UpdateType)
			)
		;

		for (auto &OnRegisterDistributedApp : Application.m_OnRegisterDistributedApp)
			OnRegisterDistributedApp.f_SetResult();
		Application.m_OnRegisterDistributedApp.f_Clear();

		auto AssignSequence = ++Application.m_AppInterfaceAssignSequence;

		// A process relaunched by the agent can register directly even when the host has no launch waiting for it.
		if (Application.m_Settings.m_bDistributedApp && Application.m_pLaunchedEnvironment && Application.m_bLaunched && !Application.m_bLaunching)
			pThis->mp_pEnvironmentManager->f_ConfirmEnvironmentAppStart(pApplication) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to confirm application start");

		co_return g_ActorSubscription / [pApplication, AssignSequence, HostInfo = CallingHostInfo.f_GetHostInfo()]() -> TCFuture<void>
			{
				if (pApplication->m_bDeleted || AssignSequence != pApplication->m_AppInterfaceAssignSequence)
					co_return {};

				auto &Application = *pApplication;

				TCFuture<void> DestroyFuture = Application.m_AppInterface.f_Destroy();
				Application.m_AppInterface.f_Clear();

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Application registration lost: {}", HostInfo.f_GetDesc());

				co_await fg_Move(DestroyFuture);
				co_return {};
			}
		;
	}

	TCFuture<TCActorSubscriptionWithID<>> CAppManagerActor::CDistributedAppInterfaceServerImplementation::f_RegisterConfigFiles(CConfigFiles _ConfigFiles)
	{
		auto pThis = m_pThis;
		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		if (!pThis->mp_pHostMonitor->f_Monitor())
			co_return {};

		CCallingHostInfo CallingHostInfo = NConcurrency::fg_GetCallingHostInfo();

		// The host monitor can read configuration files for host or Local applications. Let guests register without adding their
		// inaccessible paths to the monitor.
		auto pApplication = pThis->fp_ApplicationFromHostID(CallingHostInfo.f_GetRealHostID());
		if (!pApplication)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Host '{}' is not an application on this host, so its config files are not monitored"
					, CallingHostInfo.f_GetHostInfo().f_GetDesc()
				)
			;
			co_return {};
		}

		if (auto *pEnvironment = pThis->mp_pEnvironmentManager->m_Environments.f_FindEqual(pApplication->m_Settings.m_LaunchEnvironment))
		{
			if ((*pEnvironment)->m_Settings.f_Traits().m_bRunsInGuest)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Application '{}' runs in environment '{}', whose config files are not monitored"
						, pApplication->m_Name
						, (*pEnvironment)->m_Name
					)
				;
				co_return {};
			}
		}

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Host '{}' registered config files: {}"
				, CallingHostInfo.f_GetHostInfo().f_GetDesc()
				, CStr::fs_ToStr(_ConfigFiles.m_Files).f_Trim()
			)
		;

		co_return co_await pThis->mp_pHostMonitor->f_Monitor()(&CHostMonitor::f_MonitorConfigs, fg_Move(_ConfigFiles));
	}

	TCFuture<TCDistributedActorInterfaceWithID<CDistributedAppSensorReporter>> CAppManagerActor::CDistributedAppInterfaceServerImplementation::f_GetSensorReporter()
	{
		auto pThis = m_pThis;
		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		CCallingHostInfo CallingHostInfo = NConcurrency::fg_GetCallingHostInfo();

		auto pApplication = pThis->fp_ApplicationFromHostID(CallingHostInfo.f_GetRealHostID());
		if (!pApplication && !pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(CallingHostInfo.f_GetRealHostID()))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Unassociated application requested sensor reporter: {}", CallingHostInfo.f_GetHostInfo().f_GetDesc());
			co_return DErrorInstance("Application not associated with your host");
		}

		if (!pThis->mp_SensorReporterInterface.m_pActor)
			co_return DErrorInstance("Sensor reporter is not available");

		co_return TCDistributedActorInterfaceWithID<CDistributedAppSensorReporter>
			(
				pThis->mp_SensorReporterInterface.m_Actor->f_ShareInterface<CDistributedAppSensorReporter>()
				, g_ActorSubscription / []
				{
				}
			)
		;
	}

	TCFuture<TCDistributedActorInterfaceWithID<CDistributedAppLogReporter>> CAppManagerActor::CDistributedAppInterfaceServerImplementation::f_GetLogReporter()
	{
		auto pThis = m_pThis;
		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		CCallingHostInfo CallingHostInfo = NConcurrency::fg_GetCallingHostInfo();

		auto pApplication = pThis->fp_ApplicationFromHostID(CallingHostInfo.f_GetRealHostID());
		if (!pApplication && !pThis->mp_pEnvironmentManager->f_EnvironmentFromHostID(CallingHostInfo.f_GetRealHostID()))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Unassociated application requested log reporter: {}", CallingHostInfo.f_GetHostInfo().f_GetDesc());
			co_return DErrorInstance("Application not associated with your host");
		}

		if (!pThis->mp_LogReporterInterface.m_pActor)
			co_return DErrorInstance("Log reporter is not available");

		co_return TCDistributedActorInterfaceWithID<CDistributedAppLogReporter>
			(
				pThis->mp_LogReporterInterface.m_Actor->f_ShareInterface<CDistributedAppLogReporter>()
				, g_ActorSubscription / []
				{
				}
			)
		;
	}

	TCFuture<void> CAppManagerActor::fp_PublishAppInterface()
	{
		return mp_AppInterfaceServer.f_Publish<CDistributedAppInterfaceServer>(mp_State.m_DistributionManager, this);
	}
}
