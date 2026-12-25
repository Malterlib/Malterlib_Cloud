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

	namespace
	{
		constexpr fp64 gc_ShutdownPauseReportingSeconds = 10.0;
	}

	TCFuture<void> CAppManagerActor::fp_StopApplicationsAtShutdown(TCVector<TCSharedPointer<CApplication>> _Applications)
	{
		// The timeout ends the wait only. Let an encrypted storage close finish because interrupting it can leave an imported pool or an
		// open device.
		TCFutureVector<uint32> ApplicationStops;
		for (auto &pApplication : _Applications)
			pApplication->f_Stop(EStopFlag_CloseEncryption) > ApplicationStops;

		auto StopResults = co_await fg_AllDoneWrapped(ApplicationStops).f_Timeout(mp_Shutdown.f_GracefulTimeLeft(), "Graceful application stop timed out").f_Wrap();

		bool bTerminate = !StopResults;
		if (StopResults)
		{
			for (auto &StopResult : *StopResults)
			{
				if (StopResult)
					continue;

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Application stop failed during shutdown. {}", StopResult.f_GetExceptionStr());
				bTerminate = true;
			}
		}
		else
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "The graceful application stop wait timed out. {}", StopResults.f_GetExceptionStr());

		if (!bTerminate)
			co_return {};

		TCFutureVector<uint32> Terminations;
		for (auto &pApplication : _Applications)
		{
			if (pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>())
				fg_TempCopy(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>())(&CProcessLaunchActor::f_TerminateProcessTree) > Terminations;
		}

		co_await fg_AllDone(Terminations).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out terminating the applications at shutdown").f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to terminate the applications at shutdown")
		;

		co_return {};
	}

	void CAppManagerActor::fp_StopApp_EndWork()
	{
		// Cancel updates before releasing waits that could resume into replacement. Let an active replacement save matching state if
		// it finishes.
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			if (auto pUpdate = pUpdateWeak.f_Lock())
				pUpdate->m_bCancelOnAppManagerStop = true;
		}

		mp_Shutdown.f_EndLaunches();

		// Stopping patching releases the package manager so an application update waiting for it can finish shutting down.
		mp_pHostMonitor->f_EndPatching();

		mp_pEnvironmentManager->f_EndColimaWaitsAtShutdown();

		mp_Shutdown.f_AbortWork();

		for (auto &pApplication : mp_Applications)
		{
			fp_AbortPendingDistributedAppWaits(*pApplication, "The AppManager is shutting down");

			if (pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
				mp_Shutdown.f_SetInProcessDestroyDeadline(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>());
		}

		// End application startup waits, version requests and notification waits. Subscribers still receive notifications in order.
		mp_Shutdown.f_EndWaits();

		// Close admission to new guest work at shutdown. Environment stops end work inside the guest, while storage close can still need to
		// wait for host staging writes.
		mp_pEnvironmentManager->f_CloseGuestWorkAtShutdown();

		for (auto &Download : mp_Downloads)
		{
			if (Download.m_ReceiveDestroy)
				continue;

			TCActor<CFileTransferReceive> Receive = Download.m_DownloadVersionReceive;
			Download.m_ReceiveDestroy = fg_Move(Receive).f_Destroy();
		}
	}

	// Keep parents in the same shutdown group as their updating children because a parent's stop can close the child's storage.
	TCSet<CStr> CAppManagerActor::fp_StopApp_FindUpdatingApplications()
	{
		TCSet<CStr> UpdatingApplications;
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (!pUpdate || pUpdate->m_pApplication->m_bDeleted) // The name can belong to a new application
				continue;

			for (CStr Name = pUpdate->m_pApplication->m_Name; !Name.f_IsEmpty() && !UpdatingApplications.f_FindEqual(Name);)
			{
				UpdatingApplications[Name];
				auto *pApplication = mp_Applications.f_FindEqual(Name);
				Name = pApplication ? (*pApplication)->m_Settings.m_ParentApplication : CStr();
			}
		}

		return UpdatingApplications;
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

		co_await mp_pUpdateNotifier->f_DestroySubscriptions();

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

		if (mp_pEnvironmentAgent)
			co_await mp_pEnvironmentAgent->f_DestroyHostConnection();

		co_await mp_EnvironmentHostInterface.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy environment host interface");
		co_await mp_RemoteAppManagers.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy remote app managers interface subscription");
		co_await mp_AppInterfaceServer.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy app interface server");

		co_await mp_KeyManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy key manager interface subscription");
		co_await mp_VersionManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy version manager interface subscription");
		co_await mp_CloudManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy cloud manager interface subscription");

		co_await mp_pHostMonitor->f_Destroy();

		// Keep the reference so a later launch receives an error from the destroyed actor.
		if (mp_OSDependencyInstaller)
			co_await fg_TempCopy(mp_OSDependencyInstaller).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy the OS dependency installer");

		mp_pUpdateNotifier->f_DestroySequencer();
		co_await fg_Move(mp_EncryptionSensorReporterSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter sequencer");
		co_await fg_Move(mp_EncryptionSensorReporter.m_fReportReadings).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter");

		co_return {};
	}

	// Reserve time after the graceful deadline for force-stops and final cleanup.
	TCFuture<void> CAppManagerActor::fp_StopApp()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Shutting down within {} seconds", mp_Settings.m_KillHostsTimeoutOnShutdown);

		mp_Shutdown.f_BeginShutdown(mp_Settings.m_KillHostsTimeoutOnShutdown);

		fp_StopApp_EndWork();

		co_await mp_pHostMonitor->f_CancelScheduledReboot();

		co_await fp_PauseReporting().f_Timeout(fg_Min(gc_ShutdownPauseReportingSeconds, mp_Shutdown.f_GracefulTimeLeft()), "Timed out pausing reporting at shutdown").f_Wrap()
			> LogError.f_Warning("Failed to pause reporting at shutdown")
		;

		// Stop environments in parallel with application and update waits. Graceful guest stops need the agent connections while they are
		// still open.
		TCFuture<void> EnvironmentStops = mp_pEnvironmentManager->f_StopEnvironmentsAtShutdown();

		TCVector<TCSharedPointer<CApplication>> UpdatingStops;
		TCVector<TCSharedPointer<CApplication>> OtherStops;
		{
			auto UpdatingApplications = fp_StopApp_FindUpdatingApplications();
			for (auto &pApplication : mp_Applications)
				(UpdatingApplications.f_FindEqual(pApplication->m_Name) ? UpdatingStops : OtherStops).f_Insert(pApplication);
		}

		TCFuture<void> OtherApplicationStops = fp_StopApplicationsAtShutdown(fg_Move(OtherStops));

		// Give updates until the graceful deadline to finish. Host replacements check cancellation between entries. If replacement is
		// interrupted, launch stays blocked because the directory can contain files from both builds.
		auto CanDestroyFuture = mp_pCanDestroy->f_Future();
		mp_pCanDestroy.f_Clear();
		co_await fg_Move(CanDestroyFuture).f_Timeout(mp_Shutdown.f_GracefulTimeLeft(), "Timed out waiting for the application updates to end").f_Wrap()
			> LogError.f_Warning("Application updates did not finish before the graceful shutdown deadline")
		;

		co_await fp_CancelAllApplicationUpdatesOnStopAppManager().f_Timeout(mp_Shutdown.f_GracefulTimeLeft(), "Timed out cancelling the application updates").f_Wrap()
			> LogError.f_Warning("Application updates did not finish before the graceful shutdown deadline")
		;

		mp_pAbortFileReplacements->f_Store(true);

		co_await fp_StopApplicationsAtShutdown(fg_Move(UpdatingStops));
		co_await fg_Move(OtherApplicationStops).f_Wrap() > LogError.f_Warning("Failed to stop applications at shutdown");

		co_await fg_Move(EnvironmentStops).f_Wrap() > LogError.f_Warning("Failed to stop environments");
		mp_Shutdown.f_EndShortCommands();

		// An earlier stop can still hold the launcher. Destroy it explicitly using the deadline already set for in-process applications.
		TCFutureVector<void> InProcessDestroys;
		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
				fg_TempCopy(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>()).f_Destroy() > InProcessDestroys;

			pApplication->f_AbortPendingLaunches();
			pApplication->f_Clear();
		}

		co_await fg_AllDone(InProcessDestroys).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying in-process applications").f_Wrap()
			> LogError.f_Warning("Failed to destroy in-process applications")
		;

		co_await fp_StopApp_DestroyInterfaces();

		co_return {};
	}

	// Cancel both sides of staging before disconnecting. Cleanup of guest files needs the agent connection while it is available.
	TCFuture<void> CAppManagerActor::fp_Destroy_AbortStages()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		TCFutureVector<void> Destroys;

		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			auto pUpdate = pUpdateWeak.f_Lock();
			if (!pUpdate)
				continue;

			if (!pUpdate->m_fStageFinish.f_IsEmpty())
				fg_Move(pUpdate->m_fStageFinish).f_Destroy() > Destroys;

			if (pUpdate->m_StageSend)
				fg_Move(pUpdate->m_StageSend).f_Destroy() > Destroys;

			if (pUpdate->m_AgentStageCleanup)
				fg_Exchange(pUpdate->m_AgentStageCleanup, nullptr)->f_Destroy() > Destroys;
		}

		if (mp_pEnvironmentAgent)
			mp_pEnvironmentAgent->f_DestroyStageReceives(Destroys);

		co_await fg_AllDone(Destroys).f_Timeout(mp_Shutdown.f_GracefulTimeLeft(), "Timed out destroying pending application stage transfers").f_Wrap()
			> LogError.f_Warning("Failed to destroy pending application stage transfers")
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fsp_TerminateLaunch(TCActor<CProcessLaunchActor> _Launch)
	{
		co_await _Launch(&CProcessLaunchActor::f_TerminateProcessTree);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fsp_DestroyLaunch(TCActor<CProcessLaunchActor> _Launch)
	{
		co_await _Launch(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to terminate the process tree of a launch");

		co_await fg_Move(_Launch).f_Destroy();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_Destroy_ForceStop()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		TCFutureVector<void> ForceStops;
		mp_pEnvironmentManager->f_ForceStopEnvironments(ForceStops);

		// Break the reference cycle between host launchers and the applications retained by their callbacks.
		TCFutureVector<void> HostLaunchDestroys;
		for (auto &pApplication : mp_Applications)
		{
			if (!pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInterfaceLaunchActor>>())
				continue;

			auto Launch = fg_Move(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInterfaceLaunchActor>>());
			pApplication->f_AbortPendingLaunches();
			pApplication->f_Clear();

			fsp_DestroyLaunch(fg_Move(Launch)) > HostLaunchDestroys;
		}

		// Break the reference cycle between in-process launchers and the applications retained by their ticket callbacks.
		TCFutureVector<void> InProcessDestroys;
		for (auto &pApplication : mp_Applications)
		{
			if (!pApplication->m_ProcessLaunch.f_IsOfType<TCActor<CDistributedAppInProcessActor>>())
				continue;

			mp_Shutdown.f_SetInProcessDestroyDeadline(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>());
			fg_TempCopy(pApplication->m_ProcessLaunch.f_GetAsType<TCActor<CDistributedAppInProcessActor>>()).f_Destroy() > InProcessDestroys;

			pApplication->f_AbortPendingLaunches();
			pApplication->f_Clear();
		}

		// Stop remaining backup clients because their callbacks retain the applications.
		TCFutureVector<void> BackupDestroys;
		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_BackupClient)
				fg_Move(pApplication->m_BackupClient).f_Destroy() > BackupDestroys;
		}

		co_await fg_AllDone(ForceStops).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out force-stopping environments").f_Wrap()
			> LogError.f_Warning("Failed to force-stop environments")
		;

		mp_Shutdown.f_EndShortCommands();

		co_await fg_AllDone(HostLaunchDestroys).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying the launches of host applications").f_Wrap()
			> LogError.f_Warning("Failed to destroy the launches of host applications")
		;

		co_await fg_AllDone(InProcessDestroys).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying in-process applications").f_Wrap()
			> LogError.f_Warning("Failed to destroy in-process applications")
		;

		co_await fg_AllDone(BackupDestroys).f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out destroying application backup clients").f_Wrap()
			> LogError.f_Warning("Failed to destroy application backup clients")
		;

		co_await mp_pEnvironmentManager->f_DestroyInstances();

		co_await mp_Shutdown.f_DestroyLauncher().f_Timeout(mp_Shutdown.f_ForceStopTimeLeft(), "Timed out stopping commands still running during shutdown").f_Wrap()
			> LogError.f_Warning("Failed to destroy the process launcher")
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_Destroy()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		// Direct actor destruction starts its own budget. If normal shutdown has started, keep the existing deadlines.
		mp_Shutdown.f_BeginDestroy(mp_Settings.m_KillHostsTimeoutOnShutdown);

		mp_pAbortFileReplacements->f_Store(true);

		mp_Shutdown.f_AbortWork();
		mp_Shutdown.f_EndLaunches();

		// Abort VM starts before any direct-destroy wait. A start waiting before boot has no running instance for the force-stop pass to
		// find.
		mp_pEnvironmentManager->f_AbortStarts();

		co_await mp_pHostMonitor->f_CancelScheduledReboot();

		// A direct actor destroy can bypass the patch cancellation requested during normal shutdown.
		mp_pHostMonitor->f_EndPatching();

		co_await fg_Move(mp_ChangeNotificationsPermissionsChangedSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy sequencer");
		// A remote version manager can take a long time to reply, so teardown proceeds while the sequencer closes.
		fg_Move(mp_SubscribePlatformsSequencer).f_Destroy() > LogError.f_Warning("Failed to destroy the platform subscription sequencer");
		co_await mp_pHostMonitor->f_DestroyConfigureSequencer();

		co_await mp_pRebootPrevention->f_Destroy();

		co_await fp_Destroy_AbortStages();

		co_await fp_Destroy_ForceStop();

		co_await CDistributedAppActor::fp_Destroy();

		if (mp_pEnvironmentAgent)
			co_await mp_pEnvironmentAgent->f_DestroyHostSocketForwarder();

		co_return {};
	}
}
