// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::fp_PauseReporting()
	{
		if (mp_PauseReportingForSecondsAtShutdown.f_IsNan())
			co_return {};

		TCFutureVector<void> Results;

		for (auto &CloudManager : mp_CloudManagers)
		{
			if (!CloudManager.m_AppManagerCloudManagerInterface)
				continue;

			CloudManager.m_AppManagerCloudManagerInterface.f_CallActor(&CAppManagerCloudManagerInterface::f_PauseReporting)(mp_PauseReportingForSecondsAtShutdown) > Results;
		}

		co_await fg_AllDone(Results);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StopApp_DestroyInterfaces()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		{
			TCFutureVector<void> Destroys;

			for (auto &Subscription : mp_ChangeNotificationSubscriptions)
			{
				if (Subscription.m_fOnChange)
					fg_Move(Subscription.m_fOnChange).f_Destroy() > Destroys;
			}

			mp_ChangeNotificationSubscriptions.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy change notification subscriptions");
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &Subscription : mp_UpdateNotificationSubscriptions)
			{
				if (Subscription.m_fOnUpdate)
					fg_Move(Subscription.m_fOnUpdate).f_Destroy() > Destroys;

				fg_Move(Subscription.m_Sequencer).f_Destroy() > Destroys;
			}
			mp_UpdateNotificationSubscriptions.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy update notification subscriptions");
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &CloudManager : mp_CloudManagers)
			{
				if (CloudManager.m_AppManagerCloudManagerInterface)
					fg_Move(CloudManager.m_AppManagerCloudManagerInterface).f_Destroy() > Destroys;
				if (CloudManager.m_SensorReporterSubscription)
					fg_Exchange(CloudManager.m_SensorReporterSubscription, nullptr)->f_Destroy() > Destroys;
				if (CloudManager.m_LogReporterSubscription)
					fg_Exchange(CloudManager.m_LogReporterSubscription, nullptr)->f_Destroy() > Destroys;
				if (CloudManager.m_ExpectedOsVersionSubscription)
					fg_Exchange(CloudManager.m_ExpectedOsVersionSubscription, nullptr)->f_Destroy() > Destroys;
			}

			mp_CloudManagers.f_Clear();

			mp_SensorReporterInterface.f_Destroy() > Destroys;
			mp_LogReporterInterface.f_Destroy() > Destroys;

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy cloud managers or reporter interfaces");
		}

		{
			auto [AppManagerInterfaceDestroyResult, AppManagerCoordinationInterfaceDestroyResult] = co_await
				(
					mp_AppManagerInterface.f_Destroy() + mp_AppManagerCoordinationInterface.f_Destroy()
				)
				.f_Wrap()
			;
			if (!AppManagerInterfaceDestroyResult)
				AppManagerInterfaceDestroyResult > LogError.f_Warning("Failed to destroy app manager interface");
			if (!AppManagerCoordinationInterfaceDestroyResult)
				AppManagerCoordinationInterfaceDestroyResult > LogError.f_Warning("Failed to destroy app manager coordination interface");
		}

		co_await mp_RemoteAppManagers.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy remote app managers interface subscription");
		co_await mp_AppInterfaceServer.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy app interface server");

		co_await mp_KeyManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy key manager interface subscription");
		co_await mp_VersionManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy version manager interface subscription");
		co_await mp_CloudManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy cloud manager interface subscription");

		if (mp_MainDirectoryMonitorSubscription)
			co_await fg_Exchange(mp_MainDirectoryMonitorSubscription, nullptr)->f_Destroy();

		if (mp_MainConfigFileMonitorSubscription)
			co_await fg_Exchange(mp_MainConfigFileMonitorSubscription, nullptr)->f_Destroy();

		if (mp_HostMonitor)
			co_await fg_Move(mp_HostMonitor).f_Destroy();

		co_await fg_Move(mp_EncryptionSensorReporterSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter sequencer");
		co_await fg_Move(mp_EncryptionSensorReporter.m_fReportReadings).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StopApp()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		if (mp_RebootScheduleTimerSubscrption)
			co_await fg_Exchange(mp_RebootScheduleTimerSubscrption, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot timer subscription");

		co_await fp_PauseReporting().f_Wrap() > LogError.f_Warning("Failed to pause reporting at shutdown");

		auto CanDestroyFuture = mp_pCanDestroy->f_Future();
		mp_pCanDestroy.f_Clear();
		co_await fg_Move(CanDestroyFuture);

		co_await fp_CancelAllApplicationUpdatesOnStopAppManager();

		{
			TCFutureVector<uint32> ApplicationStops;
			for (auto &pApplication : mp_Applications)
				pApplication->f_Stop(EStopFlag_CloseEncryption) > ApplicationStops;

			co_await fg_AllDone(ApplicationStops).f_Wrap() > LogError.f_Warning("Failed to stop applications");
		}

		for (auto &pApplication : mp_Applications)
		{
			pApplication->f_AbortPendingLaunches();
			pApplication->f_Clear();
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &Launch : mp_LaunchActors)
				fg_Move(Launch).f_Destroy() > Destroys;
			mp_LaunchActors.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy app launchers");
		}

		co_await fp_StopApp_DestroyInterfaces();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_Destroy()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		if (mp_RebootScheduleTimerSubscrption)
			co_await fg_Exchange(mp_RebootScheduleTimerSubscrption, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot timer subscription");

		co_await fg_Move(mp_ChangeNotificationsPermissionsChangedSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy sequencer");

		if (mp_SensorRebootPreventionTimerSubscription)
			co_await fg_Exchange(mp_SensorRebootPreventionTimerSubscription, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot prevention timer");

		TCFutureVector<void> SensorRebootPreventionDestroys;

		for (auto &Watch : mp_SensorRebootPreventionWatch)
		{
			if (Watch.m_SensorSubscription)
				fg_Exchange(Watch.m_SensorSubscription, nullptr)->f_Destroy() > SensorRebootPreventionDestroys;
		}

		co_await fg_AllDone(SensorRebootPreventionDestroys).f_Wrap() > LogError.f_Warning("Failed to destroy reboot prevention subscriptions");

		co_await CDistributedAppActor::fp_Destroy();

		co_return {};
	}
}
