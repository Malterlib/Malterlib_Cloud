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
		, mp_DataRoot(_Deployment.m_EnvironmentDataRoot)
		, mp_bContainer(_Deployment.m_bEnvironmentContainer)
		, mp_bLocal(_Deployment.m_bEnvironmentLocal)
	{
		if (fg_IsDaemonRun())
			fp_StartHostSocketForwarder();
	}

	bool CAppManagerActor::CEnvironmentAgentRole::f_IsContainer() const
	{
		return mp_bContainer;
	}

	bool CAppManagerActor::CEnvironmentAgentRole::f_IsLocal() const
	{
		return mp_bLocal;
	}

	bool CAppManagerActor::CEnvironmentAgentRole::f_IsHostConnected() const
	{
		return !!mp_HostActor;
	}

	CStr const &CAppManagerActor::CEnvironmentAgentRole::f_DataRoot() const
	{
		return mp_DataRoot;
	}

	void CAppManagerActor::CEnvironmentAgentRole::fp_StartHostSocketForwarder()
	{
		try
		{
			CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
			if (!CFile::fs_FileExists(ConnectFile))
				return;

			CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(ConnectFile, true), ConnectFile);

			auto *pHostPort = Json.f_GetMember("HostPort", EJsonType_Integer);
			auto *pSocketPath = Json.f_GetMember("SocketPath", EJsonType_String);
			if (!pHostPort || !pSocketPath)
				return;

			int64 HostPort = pHostPort->f_Integer();
			if (HostPort < 0 || HostPort > int64(TCLimitsInt<uint32>::mc_Max))
				DMibError("Host port {} is out of range"_f << HostPort);

			CStr SocketPath = pSocketPath->f_String();
			CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(CFile::fs_GetPath(SocketPath));

			mp_HostSocketForwarder = NVirtualization::CGuestHostSocketForwarder::fs_Start(SocketPath, uint32(HostPort));

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Forwarding '{}' to port {} of the host", SocketPath, HostPort);
		}
		catch ([[maybe_unused]] CException const &_Exception)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to forward the connection to the host: {}", _Exception);
		}
	}

	// Clear container reboot markers before monitoring starts again. The container can retain /run after an environment restart.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_RemoveContainerRebootMarkers()
	{
		if (!mp_bContainer)
			co_return {};

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				g_Dispatch(BlockingActorCheckout) / []()
				{
					for (auto &File : {CStr("/run/reboot-required"), CStr("/run/reboot-required.pkgs"), CStr("/var/run/reboot-required"), CStr("/var/run/reboot-required.pkgs")})
					{
						if (CFile::fs_FileExists(File))
							CFile::fs_DeleteFile(File);
					}
				}
			)
			.f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to clear the container's reboot markers")
		;

		co_return {};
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

	// Report package maintenance to the host so it can defer reboots and environment stops.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_ReportBusy()
	{
		if (!mp_HostActor)
			co_return {};

		co_return co_await mp_HostActor.f_CallActor(&CAppManagerEnvironmentHostInterface::f_ReportEnvironmentUpdateState)
			(mp_pThis->mp_pHostMonitor->f_IsEnvironmentPatching() || mp_pThis->mp_nOSDependencyInstalls, CStr("Installing OS updates"))
			.f_Timeout(60.0, "Timed out reporting package maintenance to the environment host")
		;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_RequestRestart()
	{
		if (!mp_HostActor)
			co_return DMibErrorInstance("Not connected to the environment host");

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Requesting an environment restart to complete OS updates");

		co_return co_await mp_HostActor.f_CallActor(&CAppManagerEnvironmentHostInterface::f_RequestEnvironmentRestart)
			(CStr("OS updates require a restart"))
			.f_Timeout(60.0, "Timed out requesting the environment restart")
		;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_ConfigureAgent(CAgentConfig _Config)
	{
		auto pThis = m_pThis;

		// Number each configuration as it arrives because package installation can delay its completion. Guard against applying older
		// monitor settings after a newer request, including settings deferred until patching ends.
		umint ConfigurationSequence = ++pThis->mp_pEnvironmentAgent->mp_ConfigurationSequence;
		uint64 iRequest = pThis->mp_pHostMonitor->f_ReceiveConfig(_Config.m_AutoUpdateConfig);

		// Report current package maintenance before waiting for the package manager on reconnect. Disconnecting cleared the host's busy
		// state.
		if (pThis->mp_pHostMonitor->f_IsEnvironmentPatching() || pThis->mp_nOSDependencyInstalls)
			co_await pThis->mp_pEnvironmentAgent->f_ReportBusy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report the environment update state");

		if (!_Config.m_AgentOSDependencies.f_IsEmpty())
		{
			TCSharedPointer<bool> pInstalls = fg_Construct(false);
			auto Result = co_await pThis->mp_OSDependencyInstaller
				(
					&COSDependencyInstallerActor::f_Install
					, fg_Move(_Config.m_AgentOSDependencies)
					, g_ActorFunctor / [pInstalls]() -> TCFuture<void>
					{
						*pInstalls = true;
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Checking OS dependencies for the agent");

						co_return {};
					}
				)
				.f_Wrap()
			;
			if (Result && *pInstalls)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Finished checking OS dependencies for the agent");
			else if (!Result)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Could not install OS dependencies used by the agent's monitor. {}", Result.f_GetExceptionStr());
		}

		// Skip the old environment package list when a newer configuration has supplied its own list.
		CStr DependencyError;
		if (!_Config.m_OSDependencies.f_IsEmpty() && ConfigurationSequence == pThis->mp_pEnvironmentAgent->mp_ConfigurationSequence)
		{
			auto Result = co_await pThis->mp_OSDependencyInstaller(&COSDependencyInstallerActor::f_Install, fg_Move(_Config.m_OSDependencies), TCActorFunctor<TCFuture<void> ()>()).f_Wrap();
			if (!Result)
				DependencyError = "Failed to install OS dependencies for the environment. {}"_f << Result.f_GetExceptionStr();
		}

		// Bound the configuration reply's wait for monitor setup. Setup can continue after the timeout.
		if (ConfigurationSequence == pThis->mp_pEnvironmentAgent->mp_ConfigurationSequence)
		{
			auto Result = co_await pThis->mp_pHostMonitor->f_ConfigureFromHost(fg_Move(_Config.m_AutoUpdateConfig), iRequest)
				.f_Timeout(60.0, "Timed out waiting for host monitor setup. Setup continues.")
				.f_Wrap()
			;
			if (!Result)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to configure the host monitor of the environment agent: {}", Result.f_GetExceptionStr());
		}

		if (!DependencyError.f_IsEmpty())
			co_return DMibErrorInstance(DependencyError);

		co_return {};
	}

#ifndef DPlatformFamily_Windows
	namespace
	{
		TCFuture<void> fg_ShutdownEnvironmentAfterDelay()
		{
			co_await fg_Timeout(2.0);

			auto BlockingActorCheckout = fg_BlockingActor();

			auto Result = co_await
				(
					g_Dispatch(BlockingActorCheckout) / []()
					{
						CStr StdOut;
						CStr StdErr;
						uint32 ExitCode = 0;
						if (!CProcessLaunch::fs_LaunchBlock("/sbin/shutdown", fg_CreateVector<CStr>("-h", "now"), StdOut, StdErr, ExitCode))
							DMibError(fg_Format("Failed to launch shutdown: {}", StdErr));

						if (ExitCode != 0)
							DMibError(fg_Format("Shutting down failed with status {}: {}", ExitCode, fg_ConcatOutput(StdOut, StdErr)));
					}
				)
				.f_Wrap()
			;

			if (!Result)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to shut down the environment: {}", Result.f_GetExceptionStr());

			co_return {};
		}
	}
#endif

	// Queue power-off without awaiting it so the reply can reach the host before the guest closes the connection.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_ShutdownEnvironment()
	{
#ifdef DPlatformFamily_Windows
		co_return DMibErrorInstance("Shutting down the environment from inside is not supported on this platform");
#else
		fg_ShutdownEnvironmentAfterDelay().f_DiscardResult();

		co_return {};
#endif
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

	// Destroy the forwarder after disconnecting because it carries the host connection.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_DestroyHostSocketForwarder()
	{
		if (mp_HostSocketForwarder)
			co_await fg_Move(mp_HostSocketForwarder).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the host socket forwarder");

		co_return {};
	}
}
