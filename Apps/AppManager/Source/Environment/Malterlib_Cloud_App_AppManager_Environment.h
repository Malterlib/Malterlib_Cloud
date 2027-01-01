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
	struct CFileApplyClosure;

	struct CEnvironment
	{
		CEnvironment(CStr const &_Name, CAppManagerActor *_pThis);

		void f_SetStatus(CStr const &_Status, CAppManagerInterface::EStatusSeverity _Severity);
		void f_ResolveHostStagingWaits();
		CEnvironmentLease f_HoldForInstall();
		CEnvironmentLease f_HoldForInstallGuestWait();
		CEnvironmentLease f_HoldForHostStaging();
		CEnvironmentLease f_HoldForFileApply();
		CEnvironmentLease f_HoldForScript();
		CEnvironmentLease f_HoldForStorageRemoval();
		CEnvironmentLease f_HoldForRestart();
		CEnvironmentLease f_HoldForStopWait();
		CEnvironmentLease f_CloseUpdateAdmission();
		CEnvironmentLease f_CloseGuestWork();
		CEnvironmentLease f_CloseGuestWorkWhileStopped();
		bool f_IsStarted() const;
		bool f_AgentUpdateDefers() const;
		bool f_AgentUpdateDefersStop(fp64 _GuestDeferralsEnd) const;
		bool f_RefusesFileApplies() const;
		bool f_GuestWorkClosed() const;
		void f_SetAgentUpdateInProgress(CStr &&_Description);
		umint f_CountExplicitStart();
		bool f_BeginStartKeepingStopMark();
		void f_CountManualStopRequest();
		bool f_ManualStopPending() const;
		void f_AbortStart();
		void f_AbortInstanceStart();
		void f_EndAgentWaits();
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
		/// Keep the manual-stop flag in saved state. Explicit starts and restarts clear it. A storage removal or VM window can boot without
		/// clearing it.
		bool m_bStoppedManually = false;
		bool m_bDataRemovalStarted = false; /// Saved before deleting data so a partly deleted environment cannot start.

		uint32 m_ListenPort = 0;

		CEnvironmentInstanceState m_InstanceState;
		TCActor<CEnvironmentActor> m_Actor;
		umint m_iInstance = 0;    /// Instance number used to discard events from older actors.
		CStr m_InstanceExitError; /// Failure or exit reported by the host launch process.

		CStr m_LaunchID;
		CStr m_AgentHostID;
		umint m_nStorageRemovals = 0;          /// The last guest storage removal can trigger a stop of the environment booted for cleanup.
		bool m_bWindowOpen = false;            /// An opening or active window session holds the image bundle.
		bool m_bSettingsRestartPending = false;
		umint m_nRestartsPending = 0;          /// Restarts (--environment-restart, guest requests) that began their stop and still start the environment again.
		bool m_bRestartAfterWindow = false;
		umint m_nPendingInstalls = 0;
		umint m_nPendingInstallGuestWaits = 0; /// Application adds currently waiting for guest staging or apply.
		umint m_nRunningScripts = 0;           /// Pending script calls, subject to the deferral limit for guest idle waits.
		umint m_nFileApplies = 0;              /// Active guest applies keep idle waits open past the guest deadline.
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
		CAppManagerGuestDeferral m_AgentConfigurationDeferral;
		fp64 m_LastAgentConfigurationStart = 0.0;
		CStr m_AgentConfigurationError;        /// Most recent configuration failure, retried before launch.
		CStr m_AgentUpdateInProgress;
		CAppManagerGuestDeferral m_AgentUpdateDeferral;
		umint m_nUpdateAdmissionClosed = 0;    /// Refuses agent updates that no operation in progress needs, until the environment stops.
		umint m_nGuestWorkClosed = 0;          /// Refuses new guest work, including applies and updates from operations already running.
		umint m_nStoppedGuestWorkClosed = 0;   /// Refuses guest work while the manual-stop flag is set.
		/// Guest work closures can refuse admission at their deadlines even while their callers are suspended.
		TCSet<CFileApplyClosure *> m_FileApplyClosures;
		bool m_bStarting = false;
		bool m_bStartAbortRequested = false;
		bool m_bInstanceStartAborted = false;        /// The current start was told to end by f_AbortInstanceStart. For its work outside the instance actor.
		bool m_bStarted = false;
		bool m_bStopping = false;
		umint m_nStopsWaitingForStart = 0;           /// Stops waiting for startup. Once startup ends, the count keeps new starts waiting for the stop.
		bool m_bForceStopped = false;
		bool m_bForceStopping = false;               /// The container or VM may still use the storage until the force-stop finishes.
		TCVector<TCPromise<void>> m_OnForceStopFinished;
		umint m_nHostStagings = 0;
		TCVector<TCPromise<void>> m_OnHostStagingsEnded;
		bool m_bRemoving = false;
		bool m_bRemovedFromState = false;            /// The removal is being saved, so the environment must not be written to the state again.
		umint m_nAutoStartDelays = 0;
		bool m_bLastStartFailed = false;             /// Automatic updates wait for a successful start or a new offer, since each attempt downloads the version again.
		CStr m_JustPulledImage;                      /// The image that the --environment-pull in progress pulled with the current runtime.
		bool m_bReplacingContainerAfterPull = false; /// New starts fail and automatic launches wait until container replacement finishes.
		umint m_nStops = 0;
		umint m_nManualStopRequests = 0;             /// Sequence of explicit stop requests, counted before they wait.
		umint m_nExplicitStarts = 0;                 /// Sequence of explicit starts and restarts, used to supersede a waiting stop.
		umint m_nStartsKeepingStopMark = 0;          /// Starts that may need to restore the manual-stop flag.
		umint m_nSucceededExplicitStarts = 0;        /// Successful explicit start and restart requests, which supersede restoration of the manual-stop flag.
		umint m_nSucceededStartsAtStopMarkClear = 0; /// Snapshot of successful explicit requests when a start or restart begins clearing the manual-stop flag.
		TCOptional<umint> m_RestartWhenIdlePending;  /// Stop sequence at the pending idle restart, used to merge requests.

		TCMap<uint64, TCFunctionMovable<void (CStr const &_Error)>> m_AgentCallEnds; /// Ends the waits of f_EndWithAgent.
		uint64 m_iAgentCall = 0;
		CStr m_AgentLostError;                                                       /// Set until the next agent connects.

		CAppManagerActor *m_pThis;
	};

	// Keep file-apply admission closed after an idle wait reaches its guest deadline. Callers hold this object across successive waits and
	// the stop.
	struct CFileApplyClosure
	{
		~CFileApplyClosure();

		void f_AddEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void f_RemoveEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void f_Close();
		void f_CloseUpdateAdmission();
		void f_End();

		TCVector<TCSharedPointer<CEnvironment>> m_Environments;
		fp64 m_Deadline = fp64::fs_Inf();
		bool m_bClosed = false;
		bool m_bEndsWithExplicitStart = false;
		bool m_bEndsWithManualStop = false;
		bool m_bAbortsStarts = false;
		bool m_bEndsWithStop = false;
		bool m_bEnded = false; /// Ending the closure releases its admission holds. Idle waits observe the flag when they next poll.
		bool m_bUpdateAdmissionClosed = false;
	};
}

#include "Malterlib_Cloud_App_AppManager_Environment.hpp"
