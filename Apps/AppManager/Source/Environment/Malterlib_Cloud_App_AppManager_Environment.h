// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Cloud/AppManager>
#include <Mib/Concurrency/ActorSequencerActor>
#include <Mib/Concurrency/DistributedAppInterface>
#include <Mib/Concurrency/DistributedAppSensorReporter>

#include "../Malterlib_Cloud_App_AppManager_EnvironmentInterface.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentActor.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentSettings.h"

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor;
	struct CEnvironmentLease;

	struct CEnvironment
	{
		CEnvironment(CStr const &_Name, CAppManagerActor *_pThis);

		void f_SetStatus(CStr const &_Status, CAppManagerInterface::EStatusSeverity _Severity);
		CEnvironmentLease f_HoldForInstall();
		CEnvironmentLease f_HoldForScript();
		CEnvironmentLease f_HoldForStopWait();
		CEnvironmentLease f_CloseUpdateAdmission();
		CEnvironmentLease f_CloseGuestWork();
		bool f_IsStarted() const;
		bool f_GuestWorkClosed() const;
		umint f_CountExplicitStart();
		bool f_BeginStartKeepingStopMark();
		void f_CountManualStopRequest();
		void f_AbortStart();
		void f_AbortInstanceStart();
		template <typename tf_CResult, typename tf_FCall>
		TCFuture<tf_CResult> f_EndWithAgent(tf_FCall &&_fCall);
		void f_EndAgentCalls(CStr const &_Error);

		CIntrusiveRefCount m_RefCount;

		CStr const m_Name;

		CEnvironmentSettings m_Settings;

		CStr m_Status = "Not started";
		CAppManagerInterface::EStatusSeverity m_StatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;

		CDistributedAppSensorReporter::CSensorReporter m_StatusSensorReporter;
		CSequencer m_StatusSensorReporterSequencer{"EnvironmentStatusSensorReporterSequencer"};
		TCOptional<CDistributedAppSensorReporter::CStatus> m_LastReporterSensorStatus;

		bool m_bDeleted = false;
		// Keep the manual-stop flag in saved state. Explicit starts and restarts clear it.
		bool m_bStoppedManually = false;

		TCActor<CEnvironmentActor> m_Actor;
		umint m_iInstance = 0;    /// Instance number used to discard events from older actors.
		CStr m_InstanceExitError; /// Failure or exit reported by the host launch process.

		CStr m_LaunchID;
		CStr m_AgentHostID;
		umint m_nPendingInstalls = 0;
		umint m_nRunningScripts = 0;                 /// Counts update-script calls through reply or timeout.
		TCDistributedActorInterface<CDistributedAppInterfaceClient> m_AgentAppInterface;
		TCDistributedActorInterface<CAppManagerEnvironmentInterface> m_AgentInterface;
		umint m_AgentAppInterfaceAssignSequence = 0;
		umint m_AgentInterfaceAssignSequence = 0;
		TCVector<TCPromise<void>> m_OnAgentConnected;
		TCVector<TCPromise<void>> m_OnStartFinished;
		TCVector<TCPromise<void>> m_OnStopFinished;
		umint m_nPendingAgentConfigurations = 0;
		umint m_AgentConfigurationSequence = 0;
		TCVector<TCPromise<void>> m_OnAgentConfigured;
		CStr m_AgentConfigurationError;              /// Most recent configuration failure, retried before launch.
		CStr m_AgentUpdateInProgress;
		umint m_nUpdateAdmissionClosed = 0;          /// Refuses agent updates that no operation in progress needs, until the environment stops.
		umint m_nGuestWorkClosed = 0;                /// Refuses new agent updates, including those of operations already running.
		bool m_bStarting = false;
		bool m_bStartAbortRequested = false;
		bool m_bStarted = false;
		bool m_bStopping = false;
		umint m_nStopsWaitingForStart = 0;           /// Stops waiting for startup. Once startup ends, the count keeps new starts waiting for the stop.
		bool m_bForceStopped = false;
		bool m_bForceStopping = false;               /// The agent may still use the storage until the force-stop finishes.
		TCVector<TCPromise<void>> m_OnForceStopFinished;
		bool m_bRemoving = false;
		bool m_bRemovedFromState = false;            /// The removal is being saved, so the environment must not be written to the state again.
		umint m_nAutoStartDelays = 0;
		umint m_nStops = 0;
		umint m_nManualStopRequests = 0;             /// Sequence of explicit stop requests, counted before they wait.
		umint m_nExplicitStarts = 0;                 /// Sequence of explicit starts and restarts, used to supersede a waiting stop.
		umint m_nStartsKeepingStopMark = 0;          /// Starts that may need to restore the manual-stop flag.
		umint m_nSucceededExplicitStarts = 0;        /// Successful explicit start and restart requests, which supersede restoration of the manual-stop flag.
		umint m_nSucceededStartsAtStopMarkClear = 0; /// Snapshot of successful explicit requests when a start or restart begins clearing the manual-stop flag.
		bool m_bRestartWhenIdlePending = false;      /// Requests join this restart while it waits for the environment to become idle.

		TCMap<uint64, TCFunctionMovable<void (CStr const &_Error)>> m_AgentCallEnds; /// Ends the waits of f_EndWithAgent.
		uint64 m_iAgentCall = 0;
		CStr m_AgentLostError;                                                       /// Set until the next agent connects.

		CAppManagerActor *m_pThis;
	};
}

#include "Malterlib_Cloud_App_AppManager_Environment.hpp"
