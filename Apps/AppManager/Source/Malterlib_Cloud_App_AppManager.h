// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>
#include <Mib/Concurrency/DistributedAppInProcess>
#include <Mib/Cloud/KeyManager>
#include <Mib/Cloud/VersionManager>
#include <Mib/Concurrency/DistributedAppInterface>
#include <Mib/Concurrency/DistributedAppInterfaceLaunch>
#include <Mib/Cloud/AppManager>
#include <Mib/Cloud/BackupManagerClient>
#include <Mib/Cloud/CloudManager>
#include <Mib/Cloud/HostMonitor>
#include <Mib/Security/UniqueUserGroup>
#include <Mib/Concurrency/ActorSequencerActor>
#include <Mib/Concurrency/DistributedAppSensorStoreLocal>
#include <Mib/Concurrency/DistributedAppLogStoreLocal>
#include <Mib/Virtualization/VirtualMachine>

#include "Malterlib_Cloud_App_AppManagerApp.h"
#include "Malterlib_Cloud_App_AppManager_CoordinationInterface.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentInterface.h"

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor : public CDistributedAppActor
	{
		CAppManagerActor();
		~CAppManagerActor();

		static void fs_ApplyEnvironmentHostName(NStr::CStr const &_HostName);

		static constexpr double mc_DefaultAutoUpdateDelay = 15.0;
		static constexpr double mc_DefaultUpdateNotificationTimeout = 60.0;
		static constexpr fp64 mc_ShortCommandTimeout = 60.0;

	private:
		using EUpdateStage = CAppManagerInterface::EUpdateStage;
		struct CFirstApplicationUpdate;

		enum EUpdateScript
		{
			EUpdateScript_PreUpdate
			, EUpdateScript_PostUpdate
			, EUpdateScript_PostLaunch
			, EUpdateScript_OnError
		};

		struct CUpdateScripts
		{
			CStr const &f_GetScript(EUpdateScript _Script) const;
			CStr f_GetName(EUpdateScript _Script) const;

			CStr m_PreUpdate;
			CStr m_PostUpdate;
			CStr m_PostLaunch;
			CStr m_OnError;
		};

		enum EApplicationSetting
		{
			EApplicationSetting_None                             = 0
			, EApplicationSetting_Executable                     = DBit(0)
			, EApplicationSetting_ExecutableParameters           = DBit(1)
			, EApplicationSetting_RunAsUser                      = DBit(2)
			, EApplicationSetting_RunAsGroup                     = DBit(3)
			, EApplicationSetting_VersionManagerApplication      = DBit(4)
			, EApplicationSetting_UpdateTags                     = DBit(5)
			, EApplicationSetting_UpdateBranches                 = DBit(6)
			, EApplicationSetting_UpdateScript_PreUpdate         = DBit(7)
			, EApplicationSetting_UpdateScript_PostUpdate        = DBit(8)
			, EApplicationSetting_UpdateScript_PostLaunch        = DBit(9)
			, EApplicationSetting_UpdateScript_OnError           = DBit(10)
			, EApplicationSetting_SelfUpdateSource               = DBit(11)
			, EApplicationSetting_EncryptionStorage              = DBit(12)
			, EApplicationSetting_ParentApplication              = DBit(13)
			, EApplicationSetting_EncryptionFileSystem           = DBit(14)
			, EApplicationSetting_UpdateGroup                    = DBit(15)
			, EApplicationSetting_DistributedApp                 = DBit(16)
			, EApplicationSetting_Dependencies                   = DBit(17)
			, EApplicationSetting_StopOnDependencyFailure        = DBit(18)
			, EApplicationSetting_BackupIncludeWildcards         = DBit(19)
			, EApplicationSetting_BackupExcludeWildcards         = DBit(20)
			, EApplicationSetting_BackupAddSyncFlagsWildcards    = DBit(21)
			, EApplicationSetting_BackupRemoveSyncFlagsWildcards = DBit(22)
			, EApplicationSetting_BackupNewBackupInterval        = DBit(23)
			, EApplicationSetting_BackupEnabled                  = DBit(24)
			, EApplicationSetting_RunAsUserPassword              = DBit(25)
			, EApplicationSetting_RunAsUserHasShell              = DBit(26)
			, EApplicationSetting_AutoUpdate                     = DBit(27)
			, EApplicationSetting_LaunchInProcess                = DBit(28)
			, EApplicationSetting_LaunchEnvironment              = DBit(29)
			, EApplicationSetting_OSDependencies                 = DBit(30)
			, EApplicationSetting_NeedUpdateSettings
			= EApplicationSetting_Executable
			| EApplicationSetting_ExecutableParameters
			| EApplicationSetting_RunAsUser
			| EApplicationSetting_RunAsGroup
			| EApplicationSetting_SelfUpdateSource
			| EApplicationSetting_LaunchInProcess
			| EApplicationSetting_LaunchEnvironment
		};

		enum EStopFlag
		{
			EStopFlag_None                  = 0
			, EStopFlag_CloseEncryption     = DBit(0)
			, EStopFlag_AutoStart           = DBit(1)
			, EStopFlag_PreventLaunchUser   = DBit(2)
			, EStopFlag_PreventLaunchUpdate = DBit(3)
		};

		struct CApplicationSettings
		{
			bool f_ParseSettings(CEJsonSorted const &_Params, EApplicationSetting &o_ChangedSettings, CStr &o_Error, bool _bRelaxed);
			void f_ApplySettings(EApplicationSetting _ChangedSettings, CApplicationSettings const &_Source);
			void f_FromVersionInfo(CVersionManager::CVersionInformation const &_Info, EApplicationSetting &o_ChangedSettings);
			void f_FromInterfaceSettings(CAppManagerInterface::CApplicationSettings const &_Settings, EApplicationSetting &o_ChangedSettings);
			void f_FromInterfaceAdd(CAppManagerInterface::CApplicationAdd const &_Settings, EApplicationSetting &o_ChangedSettings);
			EApplicationSetting f_ChangedSettings(CApplicationSettings const &_Other) const;
			bool f_Validate(CStr &o_Error) const;

			// Settings that can on never change
			CStr m_EncryptionStorage;
			CStr m_ParentApplication;
			CStr m_EncryptionFileSystem;

			// Settings that can be updated from version information
			CStr m_Executable;
			CStr m_RunAsUser;
			CStr m_RunAsGroup;
			TCVector<CStr> m_ExecutableParameters;
			bool m_bRunAsUserHasShell = false;
			bool m_bDistributedApp = false;

			NContainer::TCMap<NStr::CStr, CDirectoryManifestConfig::CDestination> m_Backup_IncludeWildcards;
			NContainer::TCSet<NStr::CStr> m_Backup_ExcludeWildcards;
			NContainer::TCMap<NStr::CStr, EDirectoryManifestSyncFlag> m_Backup_AddSyncFlagsWildcards;
			NContainer::TCMap<NStr::CStr, EDirectoryManifestSyncFlag> m_Backup_RemoveSyncFlagsWildcards;
			NTime::CTimeSpan m_Backup_NewBackupInterval = NTime::CTimeSpanConvert::fs_CreateDaySpan(1);
			TCMap<CStr, TCVector<CStr>> m_OSDependencies; /// Maps OS selectors to packages required before launch.

			// Settings that can be updated by app manager (command line or protocol)
			TCSet<CStr> m_Dependencies;
			CStr m_VersionManagerApplication;
			CStr m_UpdateGroup;
			CStr m_LaunchEnvironment;
			TCSet<CStr> m_UpdateTags;
			TCSet<CStr> m_UpdateBranches;
			CUpdateScripts m_UpdateScripts;
#ifdef DPlatformFamily_Windows
			CStrSecure m_RunAsUserPassword;
#endif
			uint32 m_AppManagerVersion = mcp_CurrentAppMangerVersion;
			bool m_bAutoUpdate = false;
			bool m_bSelfUpdateSource = false;
			bool m_bStopOnDependencyFailure = true;
			bool m_bBackupEnabled = false;
			bool m_bLaunchInProcess = false;
		};

		enum EEnvironmentSetting
		{
			EEnvironmentSetting_None                      = 0
			, EEnvironmentSetting_Type                    = DBit(0)
			, EEnvironmentSetting_AgentApplication        = DBit(1)
			, EEnvironmentSetting_AutoStart               = DBit(2)
			, EEnvironmentSetting_ParentApplication       = DBit(3)
			, EEnvironmentSetting_OSDependencies          = DBit(4)
			, EEnvironmentSetting_VMImage                 = DBit(5)
			, EEnvironmentSetting_VMBackend               = DBit(6)
			, EEnvironmentSetting_VMCPUCount              = DBit(7)
			, EEnvironmentSetting_VMMemoryMB              = DBit(8)
			, EEnvironmentSetting_VMDataDiskGB            = DBit(9)
			, EEnvironmentSetting_ContainerRuntime        = DBit(10)
			, EEnvironmentSetting_ContainerImage          = DBit(11)
			, EEnvironmentSetting_ContainerNetwork        = DBit(12)
			, EEnvironmentSetting_ContainerExtraMounts    = DBit(13)
			, EEnvironmentSetting_ContainerExtraArguments = DBit(14)
			, EEnvironmentSetting_MemoryLimit             = DBit(15)
			, EEnvironmentSetting_CPULimit                = DBit(16)
			, EEnvironmentSetting_ContainerReadOnly       = DBit(17)
		};

		struct CEnvironmentSettings
		{
			using EEnvironmentType = CAppManagerInterface::EEnvironmentType;

			bool f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error);
			void f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source);
			void f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings);
			EEnvironmentSetting f_ChangedSettings(CEnvironmentSettings const &_Other) const;
			bool f_Validate(CStr &o_Error) const;
			void f_AddPermissionQueries
				(
					NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions
					, EEnvironmentSetting _ChangedSettings
					, EEnvironmentType _Type
				)
				const
			;

			EEnvironmentType m_Type = CAppManagerInterface::EEnvironmentType_Container;
			CStr m_AgentApplication;
			CStr m_ParentApplication; /// Stores the environment under this application's directory, which can be encrypted.

			CStr m_ContainerRuntime;
			CStr m_ContainerImage;
			CStr m_ContainerNetwork;
			TCMap<CStr, CStr> m_ContainerExtraMounts;
			TCVector<CStr> m_ContainerExtraArguments;

			uint64 m_MemoryLimitMB = 0;
			fp64 m_CPULimit = 0.0;
			bool m_bContainerReadOnly = false; /// A read-only root still has a writable /tmp tmpfs.

			CStr m_VMImage;
			CStr m_VMBackend;
			uint32 m_VMCPUCount = 0;
			uint64 m_VMMemoryMB = 0;
			uint64 m_VMDataDiskGB = 0; /// Initial size of the VM data disk or Colima storage image. Zero selects the default.

			bool m_bAutoStart = true;

			TCVector<CStr> m_OSDependencies; /// Supplements the agent application's OS dependencies.
		};

		struct CFileApplyClosure;

		struct CEnvironment
		{
			CEnvironment(CStr const &_Name, CAppManagerActor *_pThis);

			void f_SetStatus(CStr const &_Status, CAppManagerInterface::EStatusSeverity _Severity);
			void f_EndHostStaging();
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

			CIntrusiveRefCount m_RefCount;

			CStr const m_Name;

			CEnvironmentSettings m_Settings;

			CStr m_Status = "Not started";
			CAppManagerInterface::EStatusSeverity m_StatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;

			CDistributedAppSensorReporter::CSensorReporter m_StatusSensorReporter;
			CSequencer m_StatusSensorReporterSequencer{"EnvironmentStatusSensorReporterSequencer"};
			TCOptional<CDistributedAppSensorReporter::CStatus> m_LastReporterSensorStatus;

			bool m_bDeleted = false;
			/// While set, only an explicit start or restart, storage removal or the VM window can boot the environment. An explicit start or restart clears it. The flag is persisted.
			bool m_bStoppedManually = false;
			bool m_bDataRemovalStarted = false; /// A removal began deleting the data, which can be partly gone, so starts are refused. The flag is persisted.

			CStr m_ContainerFingerprint;                     /// Last recorded creation fingerprint, even on failure. Empty means no fingerprint is recorded. A mismatch requires recreation.
			CStr m_ContainerLaunchID;                        /// Stays fixed for the lifetime of the container's process environment.
			CStr m_ContainerRequestTicketMagic;              /// Stays fixed for the lifetime of the container's process environment.
			NContainer::TCSet<NStr::CStr> m_ContainerMounts; /// The last launch's host paths and named volumes can keep encrypted storage busy.

			uint32 m_ListenPort = 0; /// Host port of the listen address on the shared guest network, persisted so the container fingerprint survives restarts.

			CStr m_VMMACAddress; /// Persists so the guest retains its network identity across restarts.

			CStr m_VMAgentLaunchID;           /// Saved after installation so a surviving guest agent can reconnect with its launch ID.
			CStr m_VMAgentFingerprint;        /// Identifies the files installed under m_VMAgentLaunchID.
			CStr m_VMAgentDesiredFingerprint; /// Exists only in memory.

			CStr m_LaunchID;
			CStr m_AgentHostID;
			TCActor<CDistributedAppInterfaceLaunchActor> m_AgentLaunch;
			bool m_bAgentLaunchFinished = false;         /// The launch client failed to start or exited, so there is no process to signal.
			TCVector<TCPromise<void>> m_OnAgentLaunchFinished;
			CActorSubscription m_AgentLaunchSubscription;
			CActorSubscription m_AgentTicketSubscription;
			TCActor<NVirtualization::CVirtualMachineActor> m_VMActor;
			umint m_nStorageRemovals = 0;                /// The last agent-mediated removal may stop a manually stopped environment still running or starting, with no window or teardown.
			bool m_bWindowOpen = false;                  /// Reserves the image while a window session is being prepared or running.
			bool m_bSettingsRestartPending = false;      /// A settings batch stopped the environment and has not restarted it yet.
			umint m_nRestartsPending = 0;                /// Restarts (--environment-restart, guest requests) that began their stop and still start the environment again.
			bool m_bRestartAfterWindow = false;          /// A settings batch skipped restarting the environment for the window session, which restarts it.
			umint m_nPendingInstalls = 0;                /// Counts application adds from unpacking onward.
			umint m_nPendingInstallGuestWaits = 0;       /// Counts initial installs waiting for guest staging or file application.
			umint m_nRunningScripts = 0;                 /// Counts update-script calls through reply or timeout. The guest deferral limit bounds their effect on container and VM idle waits.
			umint m_nFileApplies = 0;                    /// Counts guest file applies, which idle waits honor even after the guest deferral deadline.
			TCDistributedActorInterface<CDistributedAppInterfaceClient> m_AgentAppInterface;
			TCDistributedActorInterface<CAppManagerEnvironmentInterface> m_AgentInterface;
			umint m_AgentAppInterfaceAssignSequence = 0; /// Prevents a lost registration from clearing a newer m_AgentAppInterface.
			umint m_AgentInterfaceAssignSequence = 0;    /// Prevents a lost registration from clearing a newer m_AgentInterface.
			TCVector<TCPromise<void>> m_OnAgentConnected;
			TCVector<TCPromise<void>> m_OnStartFinished; /// Starts that joined the one in progress, resolved with its result when it ends.
			TCVector<TCPromise<void>> m_OnStopFinished;
			umint m_nPendingAgentConfigurations = 0;
			umint m_AgentConfigurationSequence = 0;      /// Only the configuration with this sequence can set m_AgentConfigurationError.
			TCVector<TCPromise<void>> m_OnAgentConfigured;
			CAppManagerGuestDeferral m_AgentConfigurationDeferral;
			fp64 m_LastAgentConfigurationStart = 0.0;    /// Time from CAppManagerGuestDeferral::fs_Now when the newest configuration request was sent.
			CStr m_AgentConfigurationError;              /// A launch retries the most recent failed configuration.
			CStr m_AgentUpdateInProgress;                /// OS update or dependency install report. The host clears it when the agent reports completion, disconnects or stops.
			CAppManagerGuestDeferral m_AgentUpdateDeferral;
			umint m_nUpdateAdmissionClosed = 0;          /// Refuses agent updates that no operation in progress needs, until the environment stops.
			umint m_nGuestWorkClosed = 0;                /// Refuses file applies and new agent updates, also those of operations in progress.
			umint m_nStoppedGuestWorkClosed = 0;         /// As m_nGuestWorkClosed, while m_bStoppedManually is set, which an explicit start clears.
			/// The closures that hold the environment, whose deadlines refuse guest work as m_nGuestWorkClosed does.
			TCSet<CFileApplyClosure *> m_FileApplyClosures;
			bool m_bStarting = false;
			bool m_bStartAbortRequested = false;         /// A stop waits for startup to abort its retries and agent connection wait.
			bool m_bStarted = false;
			bool m_bStopping = false;
			umint m_nStopsWaitingForStart = 0;           /// Stops that wait for the start in progress to end, which new starts wait for as for a stop in progress.
			bool m_bForceStopped = false;                /// The guest reached the force-stop deadline during the AppManager shutdown. Its agent interface is detached.
			bool m_bForceStopping = false;               /// The container or VM may still use the storage until the force-stop finishes.
			TCVector<TCPromise<void>> m_OnForceStopFinished;
			umint m_nHostStagings = 0;                   /// Adds and updates that write the files of an application into the storage on the host.
			TCVector<TCPromise<void>> m_OnHostStagingsEnded;
			bool m_bRemoving = false;
			umint m_nAutoStartDelays = 0;                /// Automatic starts skip the environment while the delay after a failed start runs.
			bool m_bReplacingContainerAfterPull = false; /// New starts fail and automatic launches wait until container replacement finishes.
			umint m_nStops = 0;                          /// Lets a waiting restart detect another stop before proceeding.
			umint m_nManualStopRequests = 0;             /// Counts the --environment-stop commands from their start, so a waiting restart gives way to a later one.
			umint m_nExplicitStarts = 0;                 /// Lets a waiting --environment-stop detect an --environment-start or --environment-restart meanwhile.
			umint m_nStartsKeepingStopMark = 0;          /// Explicit starts in progress that cleared the manual-stop mark or overlap one that did.
			umint m_nSucceededExplicitStarts = 0;        /// An explicit start that shutdown ends keeps the manual-stop mark only while none succeeded since it began.
			umint m_nSucceededStartsAtStopMarkClear = 0; /// m_nSucceededExplicitStarts when an explicit start last cleared the manual-stop mark.
			bool m_bRestartWhenIdlePending = false;      /// Requests join this restart while it waits for the environment to become idle.

			CAppManagerActor *m_pThis;
		};

		struct CAppManagerEnvironmentInterfaceImplementation : public CAppManagerEnvironmentInterface
		{
			TCFuture<CAgentInfo> f_GetAgentInfo() override;
			TCFuture<CStr> f_LaunchApplication(CEnvironmentLaunch _Launch) override;
			TCFuture<uint32> f_StopApplication(CStr _Name) override;
			TCFuture<void> f_RunScript(CEnvironmentScript _Script) override;
			TCFuture<CApplicationStageResult> f_StageApplicationFiles(CApplicationStage _Stage) override;
			TCFuture<void> f_ApplyApplicationFiles(CApplicationApply _Apply) override;
			TCFuture<void> f_DiscardApplicationStage(CStr _Name, CStr _StageID) override;
			TCFuture<void> f_RemoveApplicationStorage(CStr _Name) override;
			TCFuture<void> f_ConfigureAgent(CAgentConfig _Config) override;
			TCFuture<void> f_ShutdownEnvironment() override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CAppManagerEnvironmentHostInterfaceImplementation : public CAppManagerEnvironmentHostInterface
		{
			auto f_RegisterEnvironmentAgent(CStr _LaunchID, NConcurrency::TCDistributedActorInterfaceWithID<CAppManagerEnvironmentInterface> _Interface)
				-> TCFuture<NConcurrency::TCActorSubscriptionWithID<>> override
			;
			TCFuture<void> f_ReportApplicationState(CAppManagerEnvironmentInterface::CApplicationStateChange _Change) override;
			TCFuture<CStr> f_RequestApplicationConnectionTicket(CStr _LaunchID) override;
			TCFuture<void> f_ReportEnvironmentUpdateState(bool _bUpdating, CStr _Description) override;
			TCFuture<void> f_RequestEnvironmentRestart(CStr _Reason) override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		// Keeps refusing the file applies of its environments, which fp_WaitForEnvironmentIdle begins for all of them once the guest deadline
		// passed, or m_Deadline when the caller sets it, until the caller that stops the environments drops it
		struct CFileApplyClosure
		{
			~CFileApplyClosure();

			void f_AddEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment);
			void f_RemoveEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment);
			void f_Close();
			void f_CloseUpdateAdmission();
			void f_End();

			TCVector<TCSharedPointer<CEnvironment>> m_Environments;
			fp64 m_Deadline = fp64::fs_Inf();      /// Closes at this time of CAppManagerGuestDeferral::fs_Now also while no wait checks it, as during a stop.
			bool m_bClosed = false;
			bool m_bEndsWithExplicitStart = false; /// Ends at an --environment-start or --environment-restart, which supersedes the --environment-stop that holds it.
			bool m_bEndsWithManualStop = false;    /// Ends at an --environment-stop, which supersedes the restart that holds it.
			bool m_bEndsWithStop = false;          /// Ends when a stop of its environment begins, which supersedes the guest-requested restart that holds it.
			bool m_bEnded = false;                 /// Refuses no file applies any more, and the idle waits that use it end.
			bool m_bUpdateAdmissionClosed = false; /// Holds m_nUpdateAdmissionClosed of its environments until it ends.
		};

		struct CApplication
		{
			CApplication(CStr const &_Name, CAppManagerActor *_pThis);

			void f_Clear();
			void f_ClearEnvironmentLaunch();
			void f_Delete();
			void f_AbortPendingLaunches();

			TCFuture<uint32> f_Stop(EStopFlag _Flags);
			TCFuture<uint32> f_CloseEncryption(uint32 _Status);

			CStr f_GetDirectory();

			CActorSubscription f_SetInProgress(CStr const &_Description);

			bool f_NeedsEncryption() const;
			bool f_EncryptionOpened() const;
			bool f_EncryptionClosing() const;
			bool f_IsChildApp() const;
			CStr f_AgentDistributionPlatform() const;
			bool f_IsInProgress() const;
			CStr f_InProgressDescription() const;
			fp64 f_InProgressTime() const;
			TCFuture<void> f_InProgressWait();
			bool f_DependenciesSatisfied(CStr &o_State, CAppManagerInterface::EStatusSeverity &o_Severity, bool &o_bNeedsEncryption) const;
			bool f_LaunchOpensEncryption() const;
			bool f_IsLaunched() const;
			bool f_InProgressWaitsOnlyForGuest() const;

			TCVector<TCSharedPointer<CApplication>> f_GetDependents() const;

			EDistributedAppUpdateType f_GetUpdateType(bool _bBypassCoordination) const;
			CAppManagerCoordinationInterface::CAppInfo f_GetRemoteAppInfo() const;

			CIntrusiveRefCount m_RefCount;

			CStr const m_Name;

			CApplicationSettings m_Settings;

			CStr m_AssociatedHostID;
			CStr m_LaunchID;
			CStr m_EnvironmentTicketID;
			CActorSubscription m_EnvironmentTicketSubscription; /// Replacing the subscription revokes the last unused connection ticket.
			TCDistributedActorInterface<CDistributedAppInterfaceClient> m_AppInterface;
			umint m_AppInterfaceAssignSequence = 0;
			CDistributedAppInterfaceServer::CRegisterInfo m_RegisterInfo;

			// Specific version state
			TCVector<CStr> m_Files;
			TCMap<CStr, CStr> m_LowPortExecutablesToGrant; /// Maps executables that could not get low-port capabilities to the SHA-256 digests read at that point.
			CVersionManager::CVersionIDAndPlatform m_LastInstalledVersion;
			CVersionManager::CVersionInformation m_LastInstalledVersionInfo;

			CVersionManager::CVersionIDAndPlatform m_LastInstalledVersionFinished;
			CVersionManager::CVersionInformation m_LastInstalledVersionInfoFinished;

			CVersionManager::CVersionIDAndPlatform m_LastMigratedVersion; /// The add or most recent update to pass its post-update script supplies the previous version for the next update.
			CVersionManager::CVersionInformation m_LastMigratedVersionInfo;

			CVersionManager::CVersionIDAndPlatform m_LastTriedInstalledVersion;
			CVersionManager::CVersionInformation m_LastTriedInstalledVersionInfo;
			CStr m_LastTriedInstalledVersionError;

			CVersionManager::CVersionIDAndPlatform m_WantVersion;
			CVersionManager::CVersionInformation m_WantVersionInfo;

			CVersionManager::CVersionIDAndPlatform m_NewestUnconditionalVersion;
			CVersionManager::CVersionInformation m_NewestUnconditionalVersionInfo;

			CVersionManager::CVersionIDAndPlatform m_LastFailedInstalledVersion;
			CTime m_LastFailedInstalledVersionTime;
			uint32 m_LastFailedInstalledVersionRetrySequence = 0;
			EUpdateStage m_LastFailedInstalledVersionFailureStage = EUpdateStage::EUpdateStage_None;

			EUpdateStage m_WantUpdateStage = EUpdateStage::EUpdateStage_None;
			EUpdateStage m_UpdateStage = EUpdateStage::EUpdateStage_None;
			uint64 m_UpdateStartSequence = TCLimitsInt<uint64>::mc_Max;

			// State
			bool m_bPreventLaunch_User = false;
			bool m_bPreventLaunch_Update = false;
			bool m_bPreventLaunch_DelayAfterFailure = false;
			bool m_bDeleted = false;
			bool m_bStopped = false;
			bool m_bStopIncomplete = false;         /// A stop marked the application stopped and ended or failed before it stopped the process, which can still run
			bool m_bAutoStart = false;
			bool m_bOperationInProgress = false;
			bool m_bEncryptionOpened = false;
			bool m_bClosingEncryption = false;      /// Blocks new starts of environments under this application and its children while its encrypted storage closes.
			bool m_bLaunching = false;
			bool m_bLaunched = false;
			bool m_bJustUpdated = false;
			bool m_bDistributedStartupFinished = false;
			bool m_bPendingStop = false;
			bool m_bAutoLaunchWaitsForStop = false; /// An automatic launch skipped the application while it stopped, so the end of the stop checks the dependencies again.

			CDistributedAppSensorReporter::ESensorInfoFlag m_PreventRebootSensorFlags = CDistributedAppSensorReporter::ESensorInfoFlag::mc_None;
			CAppManagerGuestDeferral m_PreventRebootDeferral; /// Bounds reboot prevention requested by sensors in container and VM guests.
			umint m_nGuestWaits = 0;                          /// Counts only steps waiting for a container or VM guest.
			uint64 m_StopSequence = 0;                        /// Counts the stops that began, so a restart of the backup can tell that a stop began while it waited.

			CStr m_OperationInProgressDescription;
			CStopwatch m_OperationInProgressStopwatch;
			TCVector<TCPromise<void>> m_OnOperationInProgressFinished;

			TCVector<TCPromise<void>> m_OnRegisterDistributedApp;
			TCVector<TCPromise<void>> m_OnStartedDistributedApp;

			TCLinkedList<TCFunctionMutable<void (bool _bAborted)>> m_OnLaunchFinished;

			CStr m_LaunchStatus = "Not yet launched";
			CAppManagerInterface::EStatusSeverity m_LaunchStatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;
			CStr m_LastStdErr;
			CStr m_LastError;

			TCVariant<void, TCActor<CDistributedAppInterfaceLaunchActor>, TCActor<CDistributedAppInProcessActor>> m_ProcessLaunch;
			CActorSubscription m_ProcessLaunchSubscription;
			TCVector<TCPromise<void>> m_OnStops;

			TCSharedPointer<CEnvironment> m_pLaunchedEnvironment; /// Set before the agent launch call so ticket requests during startup can find the environment.
			TCSharedPointer<CEnvironment> m_pStoppingEnvironment; /// Identifies an agent-mediated application stop that environment teardown must await.
			TCVector<TCPromise<void>> m_OnEnvironmentStopFinished;

			CStr m_DirectoryOverride;
			bool m_bEphemeral = false;      /// The entry lives only as long as the environment agent and is never persisted.
			CStr m_EnvironmentHostAddress;  /// Address of the host AppManager that the application's distributed app interface connects to.
			CStr m_EnvironmentHostLaunchID; /// The application registers with this launch ID assigned by the host.

			CApplication *m_pParentApplication = nullptr;
			DLinkDS_Link(CApplication, m_ChildrenLink);
			DLinkDS_List(CApplication, m_ChildrenLink) m_Children;

			CAppManagerActor *m_pThis;

			TCActor<CBackupManagerClient> m_BackupClient;
			CActorSubscription m_DirectoryMonitorSubscription;
			CDistributedAppSensorReporter::CSensorReporter m_StatusSensorReporter;
			CSequencer m_StatusSensorReporterSequencer{"StatusSensorReporterSequencer"};
			TCOptional<CDistributedAppSensorReporter::CStatus> m_LastReporterSensorStatus;
		};

		struct CBashScriptOutput
		{
			CStr m_StdOut;
			CStr m_StdErr;
			uint32 m_Status = 1;
		};

		struct CVersionManagerApplication;
		struct CVersionManagerState;

		struct CVersionManagerVersion
		{
			struct CCompareApplicationByTime
			{
				COrdering_Partial operator () (CVersionManagerVersion const &_Left, CVersionManagerVersion const &_Right) const;
			};

			struct CCompareApplication
			{
				COrdering_Partial operator () (CVersionManagerVersion const &_Left, CVersionManagerVersion const &_Right) const;
				COrdering_Partial operator () (CVersionManager::CVersionIDAndPlatform const &_Left, CVersionManagerVersion const &_Right) const;
				COrdering_Partial operator () (CVersionManagerVersion const &_Left, CVersionManager::CVersionIDAndPlatform const &_Right) const;
			};

			CVersionManagerVersion(CVersionManagerState *_pVersionManager);
			~CVersionManagerVersion();
			void f_SetApplication(CVersionManagerApplication *_pApplication);
			CVersionManager::CVersionIDAndPlatform const &f_GetVersionID() const;

			CVersionManagerState *m_pVersionManager;
			CVersionManagerApplication *m_pApplication = nullptr;
			CVersionManager::CVersionInformation m_VersionInfo;
			TCAVLLink<> m_ApplicationTimeLink;
			TCAVLLink<> m_ApplicationLink;
		};

		struct CVersionManagerApplication
		{
			CVersionManagerApplication(CAppManagerActor &_This);
			CStr const &f_GetApplicationName() const;

			TCAVLTree<&CVersionManagerVersion::m_ApplicationTimeLink, CVersionManagerVersion::CCompareApplicationByTime> m_VersionsByTime;
			TCAVLTree<&CVersionManagerVersion::m_ApplicationLink, CVersionManagerVersion::CCompareApplication> m_Versions;
			CAppManagerActor &m_This;
		};

		struct CVersionManagerState
		{
			TCDistributedActor<CVersionManager> const &f_GetManager() const;

			TCMap<CStr, TCMap<CVersionManager::CVersionIDAndPlatform, CVersionManagerVersion>> m_Versions;

			CTrustedActorInfo m_HostInfo;
			CActorSubscription m_Subscription;
			TCMap<CStr, TCMap<CStr, umint>> m_ListRetrySequences; // Application -> platform -> subscribe sequence of the running listing retry
			umint m_SubscribeSequence = 0;
		};

		struct CVersionManagerDownloadState
		{
			TCActor<CFileTransferReceive> m_DownloadVersionReceive;
			CActorSubscription m_Subscription;
			TCOptional<TCFuture<void>> m_ReceiveDestroy; ///< The destroy of the receive actor that shutdown started, which the download waits for
		};

		struct CCloudManagerState
		{
			TCDistributedActor<CCloudManager> const &f_GetManager() const;

			CTrustedActorInfo m_HostInfo;
			TCDistributedActorInterface<CAppManagerCloudManagerInterface> m_AppManagerCloudManagerInterface;
			CActorSubscription m_SensorReporterSubscription;
			CActorSubscription m_LogReporterSubscription;
			CActorSubscription m_ExpectedOsVersionSubscription;
			CCloudManager::CExpectedVersions m_ExpecteOsVersions;
		};

		struct CDistributedAppInterfaceServerImplementation : public CDistributedAppInterfaceServer
		{
			auto f_RegisterDistributedApp
				(
					TCDistributedActorInterfaceWithID<CDistributedAppInterfaceClient> _ClientInterface
					, TCDistributedActorInterfaceWithID<CDistributedActorTrustManagerInterface> _TrustInterface
					, CRegisterInfo _RegisterInfo
				)
				-> TCFuture<TCActorSubscriptionWithID<>> override
			;
			TCFuture<TCActorSubscriptionWithID<>> f_RegisterConfigFiles(CConfigFiles _ConfigFiles) override;

			TCFuture<TCDistributedActorInterfaceWithID<CDistributedAppSensorReporter>> f_GetSensorReporter() override;
			TCFuture<TCDistributedActorInterfaceWithID<CDistributedAppLogReporter>> f_GetLogReporter() override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CAppManagerInterfaceImplementation : public CAppManagerInterface
		{
			TCFuture<CVersionsAvailableForUpdate> f_GetAvailableVersions(CStr _Application) override;

			TCFuture<void> f_Add(CStr _Name, CApplicationAdd _Add, CApplicationSettings _Settings) override;
			TCFuture<void> f_Remove(CStr _Name) override;
			TCFuture<void> f_RemoveWithSettings(CStr _Name, CApplicationRemoveSettings _Settings) override;
			TCFuture<void> f_RemoveInternal(CStr _Name, bool _bForce, bool _bDeleteApplicationData);

			TCFuture<void> f_Update(CStr _Name, CApplicationUpdate _Update) override;

			TCFuture<void> f_Start(CStr _Name) override;
			TCFuture<void> f_Stop(CStr _Name) override;
			TCFuture<void> f_Restart(CStr _Name) override;

			TCFuture<void> f_ChangeSettings(CStr _Name, CApplicationChangeSettings _ChangeSettings, CApplicationSettings _Settings) override;

			TCFuture<TCMap<CStr, CApplicationInfo>> f_GetInstalled() override;

			auto f_SubscribeUpdateNotifications(CSubscribeUpdateNotifications _Params) -> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>> override;
			auto f_SubscribeChangeNotifications(CSubscribeChangeNotifications _Params) -> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>> override;

			TCFuture<void> f_EnvironmentAdd(CStr _Name, CEnvironmentSettings _Settings) override;
			TCFuture<void> f_EnvironmentRemove(CStr _Name) override;
			TCFuture<void> f_EnvironmentChangeSettings(CStr _Name, CEnvironmentSettings _Settings) override;
			TCFuture<void> f_EnvironmentStart(CStr _Name) override;
			TCFuture<void> f_EnvironmentPull(CStr _Name) override;
			TCFuture<void> f_EnvironmentStop(CStr _Name) override;
			TCFuture<void> f_EnvironmentRestart(CStr _Name) override;
			TCFuture<TCMap<CStr, CEnvironmentInfo>> f_GetEnvironments() override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CUpdateNotificationSubscription
		{
			TCActorFunctor<NConcurrency::TCFuture<void> (CAppManagerInterface::CUpdateNotification _Notification)> m_fOnUpdate;
			CCallingHostInfo m_CallingHostInfo;
			CSequencer m_Sequencer{"AppManagerActor UpdateNotificationSubscription {}"_f << TCMap<CStr, CUpdateNotificationSubscription>::fs_GetKey(*this)};
			uint64 m_FirstQueuedUniqueSequence = TCLimitsInt<uint64>::mc_Max; /// The first notification queued for the subscriber, where its missed notifications end
			TCOptional<TCPromise<void>> m_Unsubscribed;                       /// Ends the wait for the running permission check or callback when the subscriber unsubscribes
			bool m_bWaitForResult = true;
		};

		struct CChangeNotificationSubscription
		{
			TCActorFunctor<NConcurrency::TCFuture<void> (CAppManagerInterface::COnChangeNotificationParams _Params)> m_fOnChange;
			CCallingHostInfo m_CallingHostInfo;
			TCSet<CStr> m_Filtered;
			TCVector<TCFunctionMovable<void ()>> m_OnInitialFinished;
			bool m_bInitialFinished = false;
			bool m_bAccessDenied = false;
			bool m_bWaitForResult = true;
		};

		enum EEncryptOperation
		{
			EEncryptOperation_Setup
			, EEncryptOperation_Open
			, EEncryptOperation_Close
		};

		enum EFindVersionFlag
		{
			EFindVersionFlag_None          = 0
			, EFindVersionFlag_RetryFailed = DBit(0)
			, EFindVersionFlag_ForAdd      = DBit(1)
		};

		struct CAppManagerCoordinationInterfaceImplementation : public CAppManagerCoordinationInterface
		{
			TCFuture<void> f_RemoveKnownHost(CStr _Group, CStr _Application, CStr _HostID) override;
			TCFuture<bool> f_HasKnownHost(CStr _Group, CStr _Application, CStr _HostID) override;
			auto f_SubscribeToAppChanges(TCActorFunctorWithID<TCFuture<void> (TCVector<CAppChange> _Changes, bool _bInitial)> _fOnChange) -> TCFuture<TCActorSubscriptionWithID<>> override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CRemoteAppManagerApp
		{
			CAppManagerCoordinationInterface::CAppInfo m_AppInfo;
		};

		struct CRemoteApplicationKey
		{
			CRemoteApplicationKey() = default;
			CRemoteApplicationKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo);
			CRemoteApplicationKey(CApplicationSettings const &_Settings);

			auto operator <=> (CRemoteApplicationKey const &_Right) const noexcept = default;

			bool f_TracksKnownHosts() const;

			template <typename tf_CStr>
			void f_Format(tf_CStr &o_Str) const;

			CStr m_Group;
			CStr m_VersionManagerApplication;
		};

		struct CRemoteApplicationWithTypeKey : public CRemoteApplicationKey
		{
			CRemoteApplicationWithTypeKey() = default;
			CRemoteApplicationWithTypeKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo, bool _bBypassCoordination);
			CRemoteApplicationWithTypeKey(CApplication const &_Application, bool _bBypassCoordination);

			CRemoteApplicationKey const &f_WithoutType() const;

			auto operator <=> (CRemoteApplicationWithTypeKey const &_Right) const noexcept = default;

			template <typename tf_CStr>
			void f_Format(tf_CStr &o_Str) const;

			EDistributedAppUpdateType m_UpdateType = EDistributedAppUpdateType_Independent;
		};

		struct CKnownHostRemoval
		{
			bool f_Matches(CRemoteApplicationKey const &_RemoteKey) const;

			CStr m_Group;
			CStr m_Application;
			CStr m_HostID;
		};

		struct CRemoteAppManager
		{
			struct CCompareActor
			{
				auto &operator () (CRemoteAppManager const &_Node) const;
			};

			CStr const &f_GetHostID() const;

			void f_Clear();

			TCAVLLink<> m_ByActorLink;

			TCDistributedActor<CAppManagerCoordinationInterface> m_Actor;
			CTrustedActorInfo m_HostInfo;
			TCActorFunctor<TCFuture<void> (TCVector<CAppManagerCoordinationInterface::CAppChange> _Changes, bool _bInitial)> m_fOnChange;
			CActorSubscription m_OnChangeSubscription;
			umint m_iOnChangeSubscriptionSequence = 0;
			bool m_bInitialStateReceived = false;

			TCMap<CStr, CRemoteAppManagerApp> m_AppInfos;
			TCMap<CRemoteApplicationKey, TCSet<CStr>> m_KnownApplications;
		};

		struct CUpdateApplicationState
		{
			CUpdateApplicationState() = default;
			CUpdateApplicationState(CUpdateApplicationState const &_Other) = delete;
			CUpdateApplicationState(CUpdateApplicationState &&_Other) = delete;

			CExceptionPointer f_CheckAbort();
			template <typename tf_CType>
			bool f_CheckAbort(TCPromise<tf_CType> const &o_Error);

			CIntrusiveRefCountWithWeak m_RefCount;
			TCSharedPointer<CApplication> m_pApplication;
			CVersionManager::CVersionIDAndPlatform m_LastInstalledVersion;
			CVersionManager::CVersionInformation m_LastInstalledVersionInfo;
			TCFunction<void (CStr const &_Info)> m_fOnInfo;
			TCFunction<void ()> m_fUpdateVersionInfo;
			CActorSubscription m_DownloadDirectoryCleanup;
			CActorSubscription m_TemporaryDirectoryCleanup;
			CActorSubscription m_AgentStageCleanup;
			CStr m_SourcePath;
			CStr m_TempraryPath;

			TCSharedPointer<CEnvironment> m_pRemoteStorageEnvironment; /// Null when the host manages the application files.
			CStr m_AgentStageID;
			umint m_nStageEnvironmentStops = 0;                        /// The stops of the environment when staging began, and when its agent took the stage once staging sent it.
			TCActor<CFileTransferSend> m_StageSend;                    /// Transfers staged files into the environment. Destroy it to abort an in-flight transfer.
			TCActorFunctorWithID<TCFuture<void> ()> m_fStageFinish;    /// Dropping the functor uncalled aborts an in-flight receive.
			TCSharedPointer<CApplicationSettings> m_pNewSettings;
			CStrSecure m_RunAsUserPassword;                            /// The password of the run-as account the update command was given, on Windows.
			TCSet<CStr> m_AllowSourceExist;
			CAppManagerInterface::CVersionIDAndPlatform m_VersionID;
			CTime m_VersionTime;
			uint32 m_VersionRetrySequence = 0;
			TCSet<CStr> m_RequiredTags;
			TCSharedPointer<CVersionManager::CVersionInformation> m_pVersionInfo;
			TCSharedPointer<NTime::CStopwatch> m_pStopwatch;
			CTime m_StartUpdateTime;
			CStr m_UniqueUpdateID;
			CStr m_FailureHoldError;                                   /// The error of the failed build this attempt retries, which stays when a deferral keeps the hold of that failure.
			TCVector<CStr> m_Files;
			CDistributedAppAuditor m_Auditor;
			bool m_bDryRun = false;
			bool m_bUpdateSettings = true;
			bool m_bUnencrypted = false;
			bool m_bCancel = false;
			bool m_bCancelOnAppManagerStop = false;
			bool m_bReplacingFiles = false;                            /// Began replacing the application files, so shutdown doesn't cancel the update.
			bool m_bSetLastTried = false;
			bool m_bPendingSelfUpdate = false;                         /// Reports a self-update that a previous AppManager process installed.
			bool m_bReplacedSelfUpdateSource = false;                  /// Migrated the replaced files of a self update source, whose self-update is pending.
			bool m_bSuperseded = false;                                /// Another update recorded its attempt while startup finishes this self-update.
			bool m_bBypassCoordination = false;
			bool m_bFailureRecorded = false;                           /// The failure is visible in application info while the error script still runs.
			bool m_bRefusedBeforeStop = false;                         /// The environment refused the update before the old application stopped, which defers it.
			bool m_bAutomatic = false;                                 /// Started by the automatic updates, which a dependency pass retries when deferred.
		};

		struct COnAppUpdateInfoChange
		{
			CActorSubscription m_TimerSubscription;
			CActorSubscription m_DisconnectTimerSubscription;
			TCFunctionMutable<void ()> m_fOnChanged;
		};

		enum EWaitStageFlag
		{
			EWaitStageFlag_None                       = 0
			, EWaitStageFlag_IgnoreFailed             = DBit(0)
			, EWaitStageFlag_DisallowInProgressStates = DBit(1)
		};

		struct CAppLaunchResult
		{
			CStr m_StartupError;
			bool m_bQuitManager = false;
		};

		struct CPreventLaunchFlags
		{
			bool m_bUser = false;
			bool m_bUpdate = false;
			bool m_bDelayAfterFailure = false;
		};

		struct CDistributedAppSensorReporterImplementation : public CDistributedAppSensorReporter
		{
			TCFuture<CSensorReporter> f_OpenSensorReporter(CSensorInfo _SensorInfo) override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CDistributedAppLogReporterImplementation : public CDistributedAppLogReporter
		{
			TCFuture<CLogReporter> f_OpenLogReporter(CLogInfo _LogInfo) override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CPendingSelfupdate
		{
			CStr m_UniqueUpdateID;
			CStr m_Name;
			CTime m_StartUpdateTime;
			CVersionManager::CVersionIDAndPlatform m_VersionID;
			CTime m_VersionTime;
			uint32 m_VersionRetrySequence = 0;
			bool m_bVersionFromInstalled = false; /// Names the installed build, since an earlier AppManager recorded the self-update without its build.
		};

		struct CSensorRebootWatch
		{
			CStr m_Application;
			CDistributedAppSensorReporter::CSensorInfo m_SensorInfo;
			CActorSubscription m_SensorSubscription;
			TCOptional<CDistributedAppSensorReader_SensorKeyAndReading> m_LastReading;
			/// Derived from the last reading, its age and the sensor settings.
			CDistributedAppSensorReporter::ESensorInfoFlag m_PreventedFlags = CDistributedAppSensorReporter::ESensorInfoFlag::mc_None;
		};

		struct CSensorRebootPreventionCounts
		{
			umint m_nPreventRebootOnWarning = 0;
			umint m_nPreventRebootOnError = 0;
			umint m_nPreventRebootOnOutdated = 0;
		};

		struct CCheckAndLogPreventedRebootParams
		{
			bool m_bErrorOnPreventReboot = false;
			bool m_bCriticalLog = false;
			bool m_bIgnoreGuestDeferrals = false;
		};

		enum class EPreventedReboot : uint32
		{
			mc_None
			, mc_GuestDeferrals /// Only bounded deferrals from container and VM guests remain.
			, mc_Host
		};

		enum class ERebootResult : uint32
		{
			mc_NotSupported
			, mc_Scheduled
			, mc_AlreadyScheduled
		};

		enum class EEnvironmentStart : uint8
		{
			mc_UnlessStoppedManually
			, mc_EvenIfStoppedManually
		};

		struct CPackageVersionInfo
		{
			CVersionManager::CVersionIDAndPlatform m_VersionID;
			CVersionManager::CVersionInformation m_VersionInfo;
			CStr m_Application;
		};

		struct CApplicationStageReceive
		{
			TCActor<CFileTransferReceive> m_Receive;
			CStr m_Name;
			CStr m_StageDirectory;
		};

		struct CColimaEnvironmentDirectories
		{
			CStr m_StorageDirectory;
			CStr m_AgentDirectory;
			CStr m_DataDirectory;
		};

		void fp_BuildCommandLine(CDistributedAppCommandLineSpecification &o_CommandLine) override;
		void fp_BuildCommandLine_HostMonitor(CDistributedAppCommandLineSpecification &o_CommandLine);

		auto fp_RunBashScript
			(
				CStr const &_Script
				, CStr const &_Description
				, TCMap<CStr, CStr> const &_Environment
				, TCFunction<void (CStr const &_Output, TCActor<CProcessLaunchActor> const &_LaunchActor)> const &_fOnStdOutput
				, uint32 _WarningErrorStatus = TCLimitsInt<uint32>::mc_Max
			)
			-> TCFuture<CBashScriptOutput>
		;

		TCFuture<void> fp_InitApp();

		TCFuture<void> fp_InitSensor();
		TCFuture<void> fp_InitLog();
		TCFuture<void> fp_InitHostMonitor(NEncoding::CEJsonSorted _AutoUpdateConfig);
		TCFuture<void> fp_ConfigureHostMonitorFromHost(CStr _AutoUpdateConfig, uint64 _iRequest);
		void fp_ApplyPendingHostMonitorConfig();
		static CStr fsp_GetOSDependenciesFingerprint(TCMap<CStr, TCVector<CStr>> const &_Dependencies);
		TCFuture<void> fp_InstallOSDependencies(TCMap<CStr, TCVector<CStr>> _Dependencies);
		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fp_LaunchSimpleEndedAtShutdown(CProcessLaunchActor::CSimpleLaunch _Launch);
		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fp_LaunchShortCommand(CProcessLaunchActor::CSimpleLaunch _Launch, fp64 _Timeout = mc_ShortCommandTimeout);
		NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> fp_HostMonitorRebootNeededFunctor(NEncoding::CEJsonSorted const &_AutoUpdateConfig);

		TCFuture<void> fp_StartApp(NEncoding::CEJsonSorted const _Params) override;
		TCFuture<void> fp_StopEnvironmentsAtShutdown();
		TCFuture<void> fp_StopEnvironmentAtShutdown(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StopApplicationsAtShutdown(TCVector<TCSharedPointer<CApplication>> _Applications);
		fp64 fp_ShutdownGracefulTimeLeft() const;
		fp64 fp_ShutdownForceStopTimeLeft() const;
		void fp_SetInProcessDestroyDeadline(CApplication &_Application);
		void fp_EndUpdateScripts();
		void fp_EndLaunchesAtShutdown();
		void fp_EndShortCommands();
		TCFuture<void> fp_WaitForShutdownStart(uint64 &o_iWait);
		void fp_EndShutdownStartWait(uint64 _iWait);
		TCFuture<void> fp_StopApp() override;
		TCFuture<void> fp_Destroy() override;
		TCFuture<void> fp_PauseReporting();
		TCFuture<void> fp_ReadState();
		void fp_InitApplications();
		void fp_OnApplicationAdded(TCSharedPointer<CApplication> const &_pApplication);

		TCFuture<CActorSubscription> fp_SetInProgressWithWait(TCSharedPointer<CApplication> _pApplication, CStr _Description);
		void fp_ReportInProgress(TCSharedPointer<CCommandLineControl> const &_pCommandLine, CStr const &_ApplicationName);

		TCFuture<CAppLaunchResult> fp_LaunchApp(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption);
		TCFuture<CAppLaunchResult> fp_LaunchAppInternal(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption);
		void fp_DiscardPreviousAppInterface(CApplication &_Application);
		void fp_ScheduleRelaunchApp(TCSharedPointer<CApplication> const &_pApplication);
		static void fsp_CreateApplicationUserGroup
			(
				CApplicationSettings const &_Settings
				, TCFunction<void (CStr const &_Info)> const &_fLogInfo
				, CStr const &_HomeDir
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			)
		;
		static auto fsp_UpdateApplicationFilePermissions
			(
				CStr const &_ApplicationDir
				, TCSharedPointer<CApplication> const &_pApplication
				, CApplicationSettings const &_Settings
				, CVersionManager::CVersionInformation const &_FilesVersionInfo
				, TCVector<CStr> const &_Files
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
				, TCFunction<void (CStr const &_Info)> const &_fLogInfo
				, EApplicationSetting _ReassignFileOwners
				, NAtomic::TCAtomic<bool> const *_pAbort = nullptr
			)
			-> TCMap<CStr, CStr>
		;
		static void fsp_ReassignApplicationFileOwnership(CStr const &_Directory, CStr const &_User, CStr const &_Group);
		static void fsp_SetDirectoryOwnerSkippingLinks(CStr const &_Directory, CStr const &_User, CStr const &_Group);
		static void fsp_ApplyStagedApplicationFiles
			(
				CAppManagerEnvironmentInterface::CApplicationApply const &_Apply
				, CStr const &_Directory
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			)
		;
		TCFuture<void> fp_UpdateAppManagerApplicationVersion(TCSharedPointer<CApplication> _pApplication, uint32 _OldVersion);

		TCFuture<void> fp_UpdateApplicationJson(TCSharedPointer<CApplication> _pApplication);
		auto fp_RunUpdateScript
			(
				TCSharedPointer<CApplication> _pApplication
				, EUpdateScript _Script
				, CStr _Param
				, CVersionManager::CVersionIDAndPlatform _VersionID
				, CVersionManager::CVersionInformation const *_pVersionInformation
				, CVersionManager::CVersionIDAndPlatform _PreviousVersionID
				, CVersionManager::CVersionInformation _PreviousVersionInformation
				, fp64 _TimeSinceUpdateStart
				, bool _bOperationWaits
			)
			-> TCFuture<void>
		;
		TCFuture<void> fp_RunBashScript(CAppManagerEnvironmentInterface::CEnvironmentScript _Script, NStr::CStrSecure _RunAsUserPassword = {});
		TCFuture<bool> fp_SelfUpdate(TCSharedPointer<CApplication> _pApplication);
		TCFuture<ERebootResult> fp_Reboot(bool _bErrorOnPreventReboot);
		TCFuture<EPreventedReboot> fp_CheckAndLogPreventedReboot(CCheckAndLogPreventedRebootParams _Params);

		TCFuture<uint32> fp_CommandLine_EnumApplications(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_AddApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_EnableSelfUpdate(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_ChangeApplicationSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_RemoveApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_UpdateApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_StartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_StopApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_RestartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		void fp_BuildCommandLine_Environments(CDistributedAppCommandLineSpecification &o_CommandLine);
		void fp_ReadEnvironmentsState();
		TCFuture<void> fp_UpdateEnvironmentJson(TCSharedPointer<CEnvironment> _pEnvironment);
		CAppManagerInterface::CEnvironmentInfo fp_GetEnvironmentInfo(CEnvironment const &_Environment);
		TCFuture<void> fp_RegisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_UnregisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);

		auto fp_AddEnvironment
			(
				CStr _Name
				, CEnvironmentSettings _Settings
				, EEnvironmentSetting _ChangedSettings
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;
		TCFuture<void> fp_RemoveEnvironment(CStr _Name, bool _bDeleteApplicationData, TCFunction<void (CStr const &_Info)> _fOnInfo, CCallingHostInfo _CallingHostInfo);
		auto fp_ChangeEnvironmentSettings
			(
				CStr _Name
				, CEnvironmentSettings _Settings
				, EEnvironmentSetting _ChangedSettings
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;
		TCFuture<void> fp_StartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> fp_StopEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> fp_RestartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);

		TCSharedPointer<CEnvironment> fp_EnvironmentFromHostID(CStr const &_HostID);
		TCSharedPointer<CApplication> fp_GetEnvironmentParentApplication(CEnvironment const &_Environment);
		TCSharedPointer<CApplication> fp_FindEnvironmentAgentApplication(CEnvironment const &_Environment);
		TCSharedPointer<CApplication> fp_FindAgentApplication(CStr const &_AgentApplication);
		CStr fp_GetEnvironmentStorageDirectory(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentAgentDirectory(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentDataDirectory(CEnvironment const &_Environment);
		TCFuture<bool> fp_RunEnvironmentDataDeletion(TCSharedPointer<CEnvironment> _pEnvironment, TCFunctionMovable<TCFuture<bool> ()> _fDelete);
		TCFuture<bool> fp_DeleteEnvironmentStorage(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_CheckLocalEnvironmentAccounts(CEnvironmentSettings const &_Settings);
		CStr fp_CheckLocalEnvironmentApplicationAccount(CStr const &_Application, CApplicationSettings const &_NewSettings);
		CStr fp_FindEnvironmentStoringDataInApplication(CStr const &_Application);
		bool fp_EnvironmentStorageReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity);
		bool fp_EnvironmentMountsReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity, CApplication const *_pOpeningEncryption = nullptr);
		CStr fp_CheckEnvironmentStagingStorage(CEnvironment const &_Environment);
		void fp_AutoStartEnvironments();
		CStr fp_CheckEnvironmentAcceptsApplications(CStr const &_Name);
		static CStr fsp_GetEnvironmentGuestPlatform(CAppManagerInterface::EEnvironmentType _Type);
		TCFuture<void> fp_CheckEnvironmentAccess(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> fp_CheckEnvironmentRestartAccess(TCVector<CStr> _Names, CStr _Description, CCallingHostInfo _CallingHostInfo);
		auto fp_RestartEnvironmentsForSettings(TCVector<TCSharedPointer<CEnvironment>> _Environments, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine, bool _bConnected)
			-> TCFuture<uint32>
		;
		TCFuture<bool> fp_CommandLineProgress(NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine, bool _bConnected, CStr _Output, bool _bError);
		TCFuture<void> fp_EnsureOSDependencies(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> fp_EnsureEnvironmentStarted(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start = EEnvironmentStart::mc_UnlessStoppedManually);
		bool fp_EnvironmentUsesAgentSocket(TCSharedPointer<CEnvironment> const &_pEnvironment);
		CAppManagerEnvironmentSocketDirectory fp_GetEnvironmentAgentSocketDirectory(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentAgentSocketPath(CEnvironment const &_Environment);
		void fp_StartAgentHostSocketForwarder();
		TCFuture<NWeb::NHTTP::CUrl> fp_EnsureEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StartEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start);
		TCFuture<void> fp_RunEnvironmentStart(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<COnScopeExitShared> _pContainerSystemUse);
		CExceptionPointer fp_CheckEnvironmentStartStillConnected(TCSharedPointer<CEnvironment> const &_pEnvironment);
		TCFuture<void> fp_StartEnvironmentVM(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_GetEnvironmentVMBundleDirectory(CEnvironment const &_Environment);
		NVirtualization::CVirtualMachineConfig fp_BuildEnvironmentVMConfig(CEnvironment &_Environment);
		TCFuture<NVirtualization::CMacOSGuestProvisioning> fp_LoadVMImageProvisioning(CStr _BundleDirectory);
		CStr fp_GetVMBootstrapAskPassPath(CEnvironment const &_Environment);
		auto fp_BootstrapVMAgentOverSSH(TCSharedPointer<CEnvironment> _pEnvironment, NVirtualization::CMacOSGuestProvisioning _Provisioning, CStr _AgentExecutable, CStr _ConnectSettings)
			-> TCFuture<void>
		;
		TCFuture<CStr> fp_FetchVMAgentGuestLog(TCSharedPointer<CEnvironment> _pEnvironment, NVirtualization::CMacOSGuestProvisioning _Provisioning);
		void fp_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName);
		auto fp_WaitForEnvironmentIdle
			(
				TCSharedPointer<CEnvironment> _pEnvironment
				, fp64 _GuestDeferralsEnd = fp64::fs_Inf()
				, bool _bOnlyWhileStarted = false
				, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure = nullptr
			)
			-> TCFuture<void>
		;
		CStr fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment);
		TCFuture<void> fp_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment> _pEnvironment, CStr _Status, CAppManagerInterface::EStatusSeverity _Severity);
		TCFuture<void> fp_StopEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StopEnvironmentAfterAgentUpdates(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _GuestDeferralsEnd);
		void fp_StopEnvironmentAfterFailedStart(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Failure);
		TCFuture<void> fp_ForceStopGuestEnvironment(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_SetEnvironmentStoppedManually(TCSharedPointer<CEnvironment> _pEnvironment, bool _bStoppedManually);
		TCFuture<void> fp_PullEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> fp_StopEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_KillEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<bool> fp_EnvironmentContainerExists(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<bool> fp_OwnContainerSystemStopped(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_PullEnvironmentContainerImage(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_OnEnvironmentAgentConnected(TCSharedPointer<CEnvironment> _pEnvironment, TCDistributedActorInterface<CAppManagerEnvironmentInterface> _Interface);
		void fp_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_AbortPendingDistributedAppWaits(CApplication &_Application, CStr const &_Error);
		TCFuture<void> fp_WaitForApplicationRegistration(CApplication &_Application);
		TCFuture<void> fp_WaitForApplicationStartResult(TCSharedPointer<CApplication> const &_pApplication);
		TCFuture<void> fp_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication);
		void fp_SendEnvironmentAgentConfig(CEnvironment &_Environment);
		TCFuture<void> fp_WaitForEnvironmentAgentConfiguration(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment, TCOptional<fp64> _GuestDeferralsEnd = {});
		void fp_OnEnvironmentApplicationStateChange(TCSharedPointer<CEnvironment> const &_pEnvironment, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change);
		TCFuture<CStr> fp_GetEnvironmentAgentExecutable(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CStr> _pError);
		CStr fp_GetContainerRuntimeExecutable(TCSharedPointer<CEnvironment> const &_pEnvironment);
		static CStr fsp_GetContainerRuntimeExecutable(CEnvironmentSettings const &_Settings);
		CStr fp_GetContainerName(TCSharedPointer<CEnvironment> const &_pEnvironment);
		CStr fp_GetDataDeleteContainerName(TCSharedPointer<CEnvironment> const &_pEnvironment);
		CStr fp_GetEnvironmentHostName(CEnvironment const &_Environment, CStr &o_Error);
		CAppManagerContainerLaunch fp_BuildEnvironmentContainerLaunch(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_AgentExecutableName, CStr &o_Error);
		TCFuture<void> fp_RemoveEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveEnvironmentContainerByName(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveContainerNamed(TCSharedPointer<CEnvironment> _pEnvironment, CStr _ContainerName);
		bool fp_UseOwnAppleContainerSystem();
		CStr fp_GetAppleContainerAppRoot();
		void fp_ApplyAppleContainerLaunchEnvironment(CProcessLaunchParams &_LaunchParams);
		CProcessLaunchParams fp_BuildContainerCommandParams(TCSharedPointer<CEnvironment> const &_pEnvironment, TCVector<CStr> &&_Arguments);
		TCFuture<void> fp_EnsureAppleContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment);
		bool fp_UseOwnColimaSystem(TCSharedPointer<CEnvironment> const &_pEnvironment);
		bool fp_EnvironmentWaitsForSettingsRestart(TCSharedPointer<CEnvironment> const &_pEnvironment);
		bool fp_EnvironmentRefusesUpdate(TCSharedPointer<CEnvironment> const &_pEnvironment, umint _nStops);
		static bool fsp_SettingsUseOwnColimaSystem(CEnvironmentSettings const &_Settings);
		TCVector<CStr> fp_RunningColimaEnvironmentNames(CStr const &_ExcludeName);
		bool fp_EnvironmentUsesHostDataDirectory(CEnvironment const &_Environment);
		CStr fp_GetColimaAppRoot();
		CStr fp_GetColimaUser();
		CStr fp_GetColimaGroup();
		void fp_ApplyColimaLaunchEnvironment(CProcessLaunchParams &_LaunchParams);
		TCFuture<COnScopeExitShared> fp_EnsureColimaSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch = false);
		COnScopeExitShared fp_UseColimaSystem();
		TCFuture<void> fp_ForgetColimaShares();
		static void fsp_PrepareColimaEnvironmentDirectories(CColimaEnvironmentDirectories const &_Directories, CStr const &_User, CStr const &_Group);
		TCFuture<void> fp_PrepareColimaDataDirectory(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<COnScopeExitShared> fp_EnsureContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch = false);
		TCFuture<CAppLaunchResult> fp_LaunchAppInEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_AbortEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment);

		bool fp_EnvironmentUsesRemoteStorage(CEnvironment const &_Environment);
		TCSharedPointer<CEnvironment> fp_ApplicationRemoteStorageEnvironment(CApplication const &_Application);
		CStr fp_CheckParentApplicationStorage(CApplicationSettings const &_Settings);
		CStr fp_FindEnvironmentSharingVMImage(CStr const &_Name, CEnvironmentSettings const &_Settings);
		CStr fp_FindApplicationSharingEnvironmentStorage(CStr const &_Name, CApplicationSettings const &_Settings);
		TCSharedPointer<CEnvironment> fp_LaunchEnvironmentRemoteStorage(CStr const &_LaunchEnvironment);
		CStr fp_GetEnvironmentDataVolumeName(CEnvironment const &_Environment);
		TCFuture<bool> fp_EnvironmentDataVolumeExists(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_GetEnvironmentDataVolumeImagePath(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentDataVolumeMountPath(CEnvironment const &_Environment);
		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fp_RunColimaVMScript(CStr _Script, CStr _LockName, CStr _LogName);
		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fp_RunColima(TCVector<CStr> _Arguments, CStr _LogName, bool _bEndedAtShutdown);
		TCFuture<void> fp_EnsureEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<bool> fp_DeleteEnvironmentDataInCleanupContainer(TCSharedPointer<CEnvironment> _pEnvironment, CStr _ContainerName, CStr _DataDirectory);
		TCFuture<bool> fp_DeleteEnvironmentNamedDataVolume(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<bool> fp_DeleteEnvironmentDataVolumeImage(CStr _ImagePath);
		TCFuture<void> fp_StageApplicationInEnvironment(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveApplicationEnvironmentStorage(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> fp_StopEnvironmentAfterStorageRemoval(TCSharedPointer<CEnvironment> _pEnvironment, umint _nExplicitStarts);

		TCFuture<void> fp_EnsureEnvironmentDataRoot();
		TCFuture<void> fp_WaitForApplicationFilesApply(CStr _Name);
		CStr fp_GetAgentApplicationDirectory(CStr const &_Name);

		TCFuture<void> fp_RegisterWithEnvironmentHost();
		void fp_ForwardApplicationStateChange(CAppManagerEnvironmentInterface::CApplicationStateChange _Change);
		TCFuture<void> fp_ReportEnvironmentUpdateStateToHost(bool _bUpdating);
		TCFuture<void> fp_ReportEnvironmentBusyToHost();
		TCFuture<void> fp_RequestEnvironmentRestartFromHost();

		TCFuture<uint32> fp_CommandLine_EnumEnvironments(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_AddEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_ChangeEnvironmentSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_RemoveEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_StartEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_StopEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_RestartEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_EnvironmentBash(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_ColimaSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_PullEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_CreateVMImage(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
#ifdef DPlatformFamily_macOS
		TCFuture<void> fp_EndEnvironmentWindowSession(TCSharedPointer<CEnvironment> _pEnvironment, bool _bWasStarted, bool _bWindowVMMayHaveRun);
		TCFuture<uint32> fp_CommandLine_EnvironmentWindow(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_VMSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
#endif

		TCFuture<uint32> fp_CommandLine_ListAvailableVersions(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_VersionManagerList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_CloudManagerList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		TCFuture<uint32> fp_CommandLine_RemoveKnownHost(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		TCFuture<uint32> fp_CommandLine_CancelAllUpdates(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		TCFuture<uint32> fp_CommandLine_HostMonitorConfigList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_HostMonitorConfigVersionList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_HostMonitorConfigContentsGet(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		auto fp_AddApplication
			(
				CStr _Name
				, CApplicationSettings _Settings
				, EApplicationSetting _ChangedSettings
				, bool _bForceOverwrite
				, bool _bForceInstall
				, bool _bSettingsFromVersionInfo
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CStr _FromLocalFile
				, TCOptional<CVersionManager::CVersionIDAndPlatform> _Version
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;

		auto fp_ChangeApplicationSettings
			(
				CStr _Name
				, CApplicationSettings _Settings
				, EApplicationSetting _ChangedSettings
				, bool _bUpdateFromVersionInfo
				, bool _bForce
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;

		auto fp_UpdateApplication
			(
				CStr _Name
				, CAppManagerInterface::CApplicationUpdate _Update
				, CVersionManager::CVersionInformation _VersionInfo
				, CStr _FromFileName
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
				, bool _bCheckPermissions = true
				, CStrSecure _RunAsUserPassword = {}
				, bool _bAutomatic = false
			)
			-> TCFuture<void>
		;

		TCFuture<void> fp_UpdateApplicationRunProcess(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_DownloadVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_Unpack(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_StopOldApp(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_PreUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_UpdateApplicationFiles(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_SaveApplicationState(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_PostUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<bool> fp_UpdateApplication_StartNewApp(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_DeferToNextRestart(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CCanDestroyTracker> _pCanDestroy);
		TCFuture<void> fp_UpdateApplication_DeferSelfUpdateToNextStart(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		static CEJsonSortedYaml fsp_PendingSelfUpdateRecord(CUpdateApplicationState const &_State);
		static CPendingSelfupdate fsp_PendingSelfUpdateFromRecord(CEJsonSortedYaml const &_Record);
		TCFuture<void> fp_UpdateApplication_PostLaunch(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);

		TCFuture<void> fp_CancelAllApplicationUpdatesOnStopAppManager();

		void fp_StartPendingSelfUpdateReporting(CPendingSelfupdate const &_Pending);

		static void fsp_UpdateAttributes(CStr const &_File);
		static CStr fsp_FindPackageArchive(CStr const &_Source);
		static void fsp_GiveOwnerAccessToDirectories(CStr const &_Directory, NAtomic::TCAtomic<bool> const *_pAbort);
		TCFuture<CStr> fp_PreparePackageSource(CStr _Source, CStr _ArchiveDestination, CStr _ApplicationName, TCFunction<void (CStr const &_Info)> _fOnInfo);
		static auto fsp_UnpackApplication
			(
				CStr const &_Source
				, CStr const &_Destination
				, CApplicationSettings const &_Settings
				, TCVector<CStr> &o_Files
				, TCSet<CStr> const &_AllowExist
				, bool _bForceInstall
				, bool _bMoveSourceFiles
				, bool _bEnvironmentManagedStorage
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
				, NAtomic::TCAtomic<bool> const *_pAbort
			)
			-> void
		;
		TCFuture<void> fp_ChangeEncryption(TCSharedPointer<CApplication> _pApplication, EEncryptOperation _Operation, bool _bForceOverwrite);

		CStr fp_GetApplicationStopErrors(TCAsyncResult<uint32> const &_Result, CStr const &_Name);
		TCFuture<void> fp_KeyManagersUpdated();

		TCFuture<void> fp_VersionManagerResubscribeAll();
		TCFuture<void> fp_VersionManagerListPlatformVersions(CStr _Application, CStr _Platform);
		TCFuture<void> fp_VersionManagerListPlatformVersionsFrom(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform);
		TCFuture<void> fp_VersionManagerRetryListPlatformVersions(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform, umint _SubscribeSequence);
		TCFuture<void> fp_VersionManagerTryListPlatformVersionsFrom(TCDistributedActor<CVersionManager> _Manager, CStr _Application, CStr _Platform);
		void fp_VersionManagerRemoveListRetry(CVersionManagerState &o_State, CStr const &_Application, CStr const &_Platform, umint _SubscribeSequence);
		TCFuture<void> fp_VersionManagerSubscribe(TCDistributedActor<CVersionManager> _VersionManager);
		TCFuture<void> fp_VersionManagerAdded(TCDistributedActor<CVersionManager> _VersionManager, CTrustedActorInfo _Info);
		void fp_VersionManagerRemoved(TCWeakDistributedActor<CActor> const &_VersionManager);

		auto fp_StartVersionDownload(TCDistributedActor<CVersionManager> _Manager, CVersionManager::CStartDownloadVersion _StartDownload)
			-> TCFuture<CVersionManager::CStartDownloadVersion::CResult>
		;
		auto fp_DownloadApplicationFromManager(TCDistributedActor<CVersionManager> _Manager, CStr _ApplicationName, CVersionManager::CVersionIDAndPlatform _VersionID, CStr _DestinationDir)
			-> TCFuture<CVersionManager::CVersionInformation>
		;

		TCFuture<CVersionManager::CVersionInformation> fp_DownloadApplication(CStr _ApplicationName, CVersionManager::CVersionIDAndPlatform _VersionID, CStr _DestinationDir);

		auto fp_ReadPackageVersionInfo(CStr _Package, TCSet<CStr> _UpdateTags = {}) -> TCFuture<CPackageVersionInfo>;

		void fp_AutoUpdate_Update();

		auto fp_VersionIsNewer
			(
				CVersionManager::CVersionIDAndPlatform const &_LeftVersion
				, CVersionManager::CVersionInformation const &_LeftVersionInfo
				, CVersionManager::CVersionIDAndPlatform const &_RightVersion
				, CVersionManager::CVersionInformation const &_RightVersionInfo
				, TCSet<CStr> const &_RequiredTags
				, TCSet<CStr> const &_AllowedBranches
			)
			-> bool
		;

		auto fp_FindVersion
			(
				TCSharedPointer<CApplication> const &_pApplication
				, TCSet<CStr> const &_RequiredTags
				, TCSet<CStr> const &_AllowedBranches
				, CStr const &_Platform
				, CStr &o_Error
				, EFindVersionFlag _Flags
				, CVersionManager::CVersionInformation &o_VersionInfo
				, CVersionManager::CVersionIDAndPlatform &o_NewestUnconditionalVersion
				, CVersionManager::CVersionInformation &o_NewestUnconditionalVersionInfo
				, bool &o_bNewestUnconditionalVersionChanged
			)
			-> CVersionManager::CVersionIDAndPlatform
		;

		TCFuture<void> fp_SetupAppManagerInterfacePermissions();
		TCFuture<void> fp_SubscribePermissions();
		TCFuture<void> fp_RegisterPermissions();
		TCFuture<void> fp_RegisterApplicationPermissions(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> fp_UnregisterApplicationPermissions(TCSharedPointer<CApplication> _pApplication);

		TCFuture<void> fp_PublishAppInterface();
		TCFuture<void> fp_PublishAppManagerInterface();

		TCFuture<void> fp_OnUpdateEvent(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, EUpdateStage _Stage, NStr::CStr _Message);

		TCFuture<void> fp_SendUpdateNotifications(CAppManagerInterface::CUpdateNotification _Notification);
		void fp_ReleaseUpdateNotificationWaits();
		TCFuture<void> fp_SendMissedUpdateNotifications(CStr _SubscriptionID, uint64 _LastSeenNotification);
		TCFuture<void> fp_SendUpdateNotification(CStr _SubscriptionID, CAppManagerInterface::CUpdateNotification _Notification, bool _bSequence);

		CAppManagerInterface::CApplicationInfo fp_GetApplicationInfo(CApplication const &_Application);
		TCFuture<void> fp_ChangeNotifications_SendChanges(TCVector<CAppManagerInterface::CChangeNotification> _Notifications, CStr _Application);
		TCFuture<void> fp_ChangeNotifications_PermissionsChanged();
		TCFuture<void> fp_ChangeNotifications_SendInitial(CStr _SubscriptionID);
		void fp_SendAppChange_AddedOrChanged(CApplication const &_Application);
		void fp_SendAppChange_Removed(CApplication const &_Application);
		void fp_SendAppChange_Status(CApplication const &_Application);
		TCFuture<void> fp_SendAppChange_Empty(CStr _ApplicationName);

		TCFuture<void> fp_SyncNotifications(CStr _ApplicationName);

		TCFuture<void> fp_PublishCoordinationInterface();
		TCFuture<void> fp_SubscribeCoordinationInterface();
		TCFuture<void> fp_NewRemoteAppManager(CStr _HostID, TCDistributedActor<CAppManagerCoordinationInterface> _Actor);
		void fp_AddKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID, TCMap<CRemoteApplicationKey, TCSet<CStr>> &o_NewKnownHosts);
		void fp_AddKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID);
		void fp_PublishNewKnownHosts(TCMap<CRemoteApplicationKey, TCSet<CStr>> const &_NewKnownHosts);
		void fp_RemoveRemoteKnownHost(CRemoteApplicationKey const &_RemoteKey, CStr const &_HostID);
		CStr fp_CheckKnownHostDecommissioned(CKnownHostRemoval const &_Removal) const;
		TCFuture<void> fp_RemoveKnownHost(CKnownHostRemoval _Removal);
		bool fp_HasKnownHost(CKnownHostRemoval const &_Removal) const;
		void fp_SendInitialInfoToRemoteAppManager(CRemoteAppManager &_AppManager);
		void fp_OnAppUpdateInfoChange(TCSharedPointer<CApplication> const &_pApplication);
		void fp_OnAppUpdateInfoChange();
		void fp_SendAppToRemoteAppManagers(TCSharedPointer<CApplication> const &_pApplication);
		void fp_SendRemovedAppToRemoteAppManagers(TCSharedPointer<CApplication> const &_pApplication);
		void fp_BroadcastRemoteAppChange(CAppManagerCoordinationInterface::CAppChange &&_Change);
		void fp_BroadcastRemoteAppChanges(TCVector<CAppManagerCoordinationInterface::CAppChange> const &_Changes);

		void fp_AppLaunchStateChanged(TCSharedPointer<CApplication> const &_pApplication, CStr const &_State, CAppManagerInterface::EStatusSeverity _Severity);
		void fp_AppEncryptionStateChanged(TCSharedPointer<CApplication> const &_pApplication, bool _bEncrypted);
		void fp_SetAppLaunchStatus(TCSharedPointer<CApplication> const &_pApplication, CStr const &_LaunchStatus, CAppManagerInterface::EStatusSeverity _Severity);

		TCFuture<void> fp_UpdateEncryptionSensorStatus(bool _bNeedEncryption);
		TCFuture<void> fp_SetApplicationSensorStatus(TCSharedPointer<CApplication> _pApplication, CStr _LaunchStatus, CAppManagerInterface::EStatusSeverity _Severity);
		TCFuture<void> fp_Coordination_WaitForOurAppsTurnToUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_Coordination_OneAtATime_WaitForOurTurnToUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		auto fp_Coordination_WaitForAllToReachWantUpdateStage
			(
				TCSharedPointerSupportWeak<CUpdateApplicationState> _pState
				, EUpdateStage _Stage
				, fp64 _Timeout
				, EWaitStageFlag _Flags
				, TCFunctionMutable<bool ()> _fEvalState = {}
			)
			-> TCFuture<void>
		;
		auto fp_Coordination_WaitForState
			(
				TCSharedPointerSupportWeak<CUpdateApplicationState> _pState
				, fp64 _Timeout
				, TCFunctionMutable<bool (TCPromise<void> &_Promise)> _fEvalState
				, CStr _RemoteFailError
				, CStr _TimeoutError
				, CStr _KnownHostsTimeoutError
				, bool _bIgnoreFailed = false
			)
			-> TCFuture<void>
		;
		static ch8 const *fsp_UpdateTypeToStr(EDistributedAppUpdateType _UpdateType);

		TCFuture<void> fp_SetupLimits();
		void fp_UpdateLimits();
		bool fp_ApplicationCountsTowardHostLimits(CApplication const &_Application);

		bool fp_AutoStartApp(TCSharedPointer<CApplication> const &_pApplication, bool &o_bNeedEncryption);
		void fp_UpdateApplicationDependencies();

		void fp_InitialStartupFailed(CExceptionPointer const &_pException);
		void fp_LaunchWhenDependenciesSatisfied(TCSharedPointer<CApplication> const &_pApplication);
		TCFuture<void> fp_ClearPreventLaunch(TCSharedPointer<CApplication> _pApplication);
		TCFuture<CPreventLaunchFlags> fp_ClearPreventLaunchUnlessStopping(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> fp_RestorePreventLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous);
		TCFuture<void> fp_RestorePreventLaunchAfterShutdownEndedLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous, CDistributedAppAuditor _Auditor);

		void fp_ApplicationStartBackup(TCSharedPointer<CApplication> const &_pApplication);
		TCFuture<void> fp_RestartApplicationBackup(TCSharedPointer<CApplication> _pApplication);

		CStr fp_GetRunAsUser(CApplicationSettings const &_Settings) const;
		CStr fp_GetRunAsGroup(CApplicationSettings const &_Settings) const;
		CStr fp_TransformUserGroup(CStr const &_UserName) const;

		TCFuture<void> fp_CloudManagerAdded(TCDistributedActor<CCloudManager> _CloudManager, CTrustedActorInfo _Info);
		TCFuture<void> fp_CloudManagerRemoved(TCWeakDistributedActor<CActor> _CloudManager);

		TCSharedPointer<CApplication> fp_ApplicationFromHostID(CStr const &_HostID);
		TCSharedPointer<CApplication> fp_ApplicationFromLaunchID(CStr const &_LaunchID);

		TCFuture<void> fp_PerformDatabaseCleanup();
		TCFuture<void> fp_SetupDatabaseCleanup();
		TCFuture<void> fp_SetupDatabase();
		TCFuture<NDatabase::CDatabaseActor::CTransactionWrite> fp_CleanupDatabase(NDatabase::CDatabaseActor::CTransactionWrite _WriteTransaction);
		TCFuture<uint64> fp_StoreUpdateNotification(CAppManagerInterface::CUpdateNotification _Notification);
		TCFuture<uint32> fp_CommandLine_StoredUpdateNotificationList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);
		TCFuture<uint32> fp_CommandLine_StoredUpdateNotificationClear(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine);

		static CStr fsp_LimitErrorLogSize(CStr const &_String, umint _ExtraSize);

		TCFuture<void> fp_RebootPrevention_WatchSensor(TCSharedPointer<CApplication> _pApplication, CDistributedAppSensorReporter::CSensorInfo _SensorInfo);
		TCFuture<void> fp_RebootPrevention_RemoveApplication(CStr _Application);
		TCFuture<void> fp_RebootPrevention_WatchInitialSensors();
		TCFuture<void> fp_RebootPrevention_UpdateApplications();
		void fp_RebootPrevention_UpdateWatchFlags(CDistributedAppSensorReporter::CSensorInfoKey const &_Key, CSensorRebootWatch &_Watch, NTime::CTime const &_Now);
		void fp_RebootPrevention_SetWatchFlags
			(
				CDistributedAppSensorReporter::CSensorInfoKey const &_Key
				, CSensorRebootWatch &_Watch
				, CDistributedAppSensorReporter::ESensorInfoFlag _Prevented
			)
		;
		void fp_RebootPrevention_UpdateApplicationFlags(CStr const &_Application);
		void fp_RebootPrevention_RemoveWatch(CDistributedAppSensorReporter::CSensorInfoKey const &_Key);
		void fp_RebootPrevention_SetApplicationFlags(CApplication &_Application, CDistributedAppSensorReporter::ESensorInfoFlag _Prevented);
		bool fp_ApplicationPreventsReboot(CApplication const &_Application, fp64 _Now);
		bool fp_ApplicationRunsInGuest(CApplication const &_Application);
		bool fp_StopWaitsOnlyForGuests(CApplication const &_Application);
		bool fp_StopWaitsOnlyForGuests(CApplication const &_Application, TCSet<CApplication const *> &o_Visited);

		static constexpr uint32 mcp_CurrentAppMangerVersion = 0x101;

		// These directory names are reserved in the AppManager root and application directories. Application names cannot start with a dot.
		static constexpr ch8 const *mcp_pEnvironmentStorageDirectory = ".Environment";
		static constexpr ch8 const *mcp_pVMImagesDirectory = ".VMImages";

		static constexpr ch8 const *mcp_pEnvironmentDataVolumeName = "MalterlibData";
		static constexpr ch8 const *mcp_pEnvironmentDataRootVM = "/Volumes/MalterlibData";
		static constexpr ch8 const *mcp_pEnvironmentDataRootContainer = "/opt/Malterlib/Data";
		static constexpr ch8 const *mcp_pEnvironmentAgentRootContainer = "/opt/Malterlib/Agent";
		static constexpr uint32 mcp_VMAgentHostPort = 19788; /// Host virtio socket port that forwards VM guest connections to the environment listen address.

#ifdef DPlatformFamily_Windows
		TCSharedPointer<CUniqueUserGroup> mp_pUniqueUserGroup = fg_Construct("C:/M", CDistributedAppActor::mp_State.m_RootDirectory);
#else
		TCSharedPointer<CUniqueUserGroup> mp_pUniqueUserGroup = fg_Construct("/M", CDistributedAppActor::mp_State.m_RootDirectory);
#endif
#ifdef DPlatformFamily_Windows
		TCMap<CStr, CStrSecure> mp_GeneratedRunAsPasswords; /// Passwords generated by updates for run-as accounts, which updates to the same account reuse.
#endif

		TCMap<CStr, TCSharedPointer<CApplication>> mp_Applications;
		TCSet<CStr> mp_AddingApplicationNames;
		TCMap<CStr, TCSharedPointer<CApplication>> mp_AddingApplicationsInStorage; /// Keeps the checked environment storage in use until the application add finishes.
		TCMap<CStr, TCSharedPointer<CEnvironment>> mp_Environments;
		TCSet<CStr> mp_RemovingEnvironmentNames;                                   /// Prevents a name from being reused while its listen and permissions are being removed.
		TCTrustedActorSubscription<CKeyManager> mp_KeyManagerSubscription;
		TCTrustedActorSubscription<CVersionManager> mp_VersionManagerSubscription;
		TCTrustedActorSubscription<CCloudManager> mp_CloudManagerSubscription;
		TCSet<CStr> mp_KnownPlatforms;
		TCSet<CStr> mp_CreatingVMImageBundles;                                     /// Lowercase bundle paths reserved against boot while the images are being created.

		fp32 mp_PauseReportingForSecondsAtShutdown = 60.0;
		umint mp_nAutoUpdateDelays = 0;

		bool mp_bPendingAutoUpdate = false;
		bool mp_bUpdatingLimits = false;
		bool mp_bUpdateLimitsAgain = false;  /// Totals changed while the limits script ran.
		bool mp_bLogLaunchesToStdErr = false;
		bool mp_bPendingSelfUpdateInProgress = false;
		bool mp_bEnableApplicationStatusSensors = true;
		bool mp_bEnableEncryptionStatusSensors = true;
		bool mp_bAppleContainerSystemReady = false;
		bool mp_bAppleContainerSystemStarting = false;
		TCVector<TCPromise<void>> mp_OnAppleContainerSystemReady;
		bool mp_bColimaSystemReady = false;
		bool mp_bColimaSystemStarting = false;
		CStr mp_ColimaConfigFingerprint;
		umint mp_ColimaSharesGeneration = 0; /// Invalidates shares computed by a start that was in progress when shares were forgotten.
		TCVector<TCPromise<void>> mp_OnColimaSystemReady;
		uint32 mp_ColimaCPUCount = 0;        /// Zero selects the Colima default.
		uint64 mp_ColimaMemoryMB = 0;        /// Zero selects the Colima default.
		uint64 mp_ColimaDiskGB = 0;          /// Zero keeps the Colima profile's disk size.

		bool mp_bColimaSystemRestarting = false; /// A start or restart of the Colima VM runs, after it waited for the uses to end. New uses wait for it.
		bool mp_bColimaSystemStopped = false;    /// A start or restart has the Colima VM down or booting, with no container running in it.
		umint mp_nColimaSystemUses = 0;          /// Operations that run commands in the Colima VM.
		umint mp_nColimaSettingsBatches = 0;     /// --colima-settings commands that changed the settings of the Colima VM and still restart its environments.
		TCVector<TCPromise<void>> mp_OnColimaSystemUnused;

		bool mp_bVMWindow = false; /// Host the VM in a window at startup if a graphical session is available.

		fp64 mp_AutoUpdateDelay = mc_DefaultAutoUpdateDelay;
		fp64 mp_UpdateNotificationTimeout = mc_DefaultUpdateNotificationTimeout; /// How long an update waits for a subscriber that waits for its notifications to handle one
		TCOptional<fp64> mp_ShutdownTimeoutOverride;                             /// The --shutdown-timeout given in place of the default, which a self-update passes on
		TCMap<uint64, TCPromise<void>> mp_UpdateNotificationWaitReleases;        /// Ends the waits of updates for their notifications when shutdown starts.
		uint64 mp_iUpdateNotificationWaitRelease = 0;
		TCMap<uint64, TCFunctionMovable<void ()>> mp_BashScriptAborts;           /// Ends the update scripts that run when shutdown starts.
		uint64 mp_iBashScriptAbort = 0;
		bool mp_bUpdateNotificationWaitsReleased = false;                        /// Shutdown started, so updates no longer wait for their notifications.

		TCActor<CDatabaseActor> mp_DatabaseActor;

		CStr mp_DatabaseUniqueKey;
		uint64 mp_LastUpdateSequence = 0;

		CActorSubscription mp_CleanupTimerSubscription;
		uint64 mp_RetentionDays = 0;

		DMibActorEntries(Owner) TCMap<CStr, CVersionManagerDownloadState> mp_Downloads;

		TCMap<CStr, CVersionManagerApplication> mp_VersionManagerApplications;
		TCMap<TCDistributedActor<CVersionManager>, CVersionManagerState> mp_VersionManagers;

		TCMap<TCDistributedActor<CCloudManager>, CCloudManagerState> mp_CloudManagers;

		TCDistributedActorInstance<CDistributedAppInterfaceServerImplementation> mp_AppInterfaceServer;
		TCDistributedActorInstance<CAppManagerInterfaceImplementation> mp_AppManagerInterface;
		TCDistributedActorInstance<CAppManagerCoordinationInterfaceImplementation> mp_AppManagerCoordinationInterface;
		TCDistributedActorInstance<CAppManagerEnvironmentInterfaceImplementation> mp_EnvironmentInterface;
		TCDistributedActorInstance<CAppManagerEnvironmentHostInterfaceImplementation> mp_EnvironmentHostInterface;
		TCTrustedActorSubscription<CAppManagerEnvironmentHostInterface> mp_EnvironmentHostActors;
		TCDistributedActor<CAppManagerEnvironmentHostInterface> mp_EnvironmentHostActor;
		CActorSubscription mp_EnvironmentHostRegistration;
		bool mp_bEnvironmentAgent = false;
		bool mp_bStoppingApp = false;                                       /// In-progress starts must abandon long retries because shutdown waits for them.
		bool mp_bEnvironmentContainer = false;                              /// A container uses the kernel of its host or outer VM.
		bool mp_bEnvironmentLocal = false;                                  /// A Local agent shares the OS of the host, which the host AppManager maintains.
		CStr mp_EnvironmentHostID;                                          /// The deployment settings supply the launching AppManager's host ID.
		CStr mp_EnvironmentDataRoot;                                        /// The deployment settings supply the root of environment-managed application storage.
		bool mp_bEnvironmentPatching = false;                               /// The agent reports an in-progress patch installation again when the host reconnects.
		umint mp_AgentConfigurationSequence = 0;                            /// Counts the configurations the agent received from its host.
		umint mp_nEnvironmentOSDependencyInstalls = 0;                      /// The agent reports dependency installations like OS updates to prevent reboots during them.
		bool mp_bEnvironmentDataRootReady = false;
		bool mp_bEnvironmentDataRootPreparing = false;
		TCVector<TCPromise<void>> mp_OnEnvironmentDataRootReady;
		TCMap<CStr, TCVector<TCPromise<void>>> mp_ApplyingApplicationFiles; /// Waiters for an in-progress file apply, keyed by application name.

		TCActor<NVirtualization::CGuestHostSocketForwarder> mp_AgentHostSocketForwarder; /// Forwards a VM guest's connection to the environment listen address.

		TCMap<CStr, CApplicationStageReceive> mp_ApplicationStageReceives; /// Stage receives keyed by stage ID. Dropping a stage's finish functor aborts its in-flight receive.

		CTrustedPermissionSubscription mp_Permissions;

		TCMap<CStr, CUpdateNotificationSubscription> mp_UpdateNotificationSubscriptions;
		CSequencer mp_UpdateNotificationSequencer{"AppManagerActor UpdateNotificationSequencer"}; /// Queues update notifications for the subscribers in the order they are stored.
		TCTrustedActorSubscription<CAppManagerCoordinationInterface> mp_RemoteAppManagers;

		TCMap<CStr, CChangeNotificationSubscription> mp_ChangeNotificationSubscriptions;
		CSequencer mp_ChangeNotificationsPermissionsChangedSequencer{"AppManagerActor ChangeNotificationsPermissionsChangedSequencer"};

		TCMap<CStr, CRemoteAppManager> mp_RemoteAppManagerState;
		TCAVLTree<&CRemoteAppManager::m_ByActorLink, CRemoteAppManager::CCompareActor> mp_RemoteAppManagerStateByActor;
		TCMap<CRemoteApplicationKey, TCSet<CStr>> mp_KnownRemoteApplications;
		TCSet<TCSharedPointerSupportWeak<COnAppUpdateInfoChange>> mp_OnAppUpdateInfoChange;

		TCSharedPointer<CCanDestroyTracker> mp_pCanDestroy = fg_Construct();
		TCVector<TCActor<CProcessLaunchActor>> mp_LaunchActors;

		TCPromise<void> mp_InitialStartupResult;
		TCFuture<void> mp_InitialStartupResultFuture;
		umint mp_PendingAutoLaunches = 0;

		uint64 mp_AppStageChangeSequence = 0;

		TCSet<TCWeakPointer<CUpdateApplicationState>> mp_RunningUpdates;
		TCWeakPointer<CUpdateApplicationState> mp_pPendingSelfUpdate; /// Non-owning reference so application info can report a self-update that startup is finishing.

		TCPromise<void> mp_CancelRunningUpdatesOnStopAppManagerPromise;

		TCActor<CDistributedAppSensorStoreLocal> mp_SensorStore;
		TCDistributedActorInstance<CDistributedAppSensorReporterImplementation> mp_SensorReporterInterface;

		TCActor<CDistributedAppLogStoreLocal> mp_LogStore;
		TCDistributedActorInstance<CDistributedAppLogReporterImplementation> mp_LogReporterInterface;

		fp64 mp_HostMonitorInterval = CHostMonitor::mc_DefaultHostMonitorInterval;
		fp64 mp_HostMonitorPatchInterval = CHostMonitor::mc_DefaultHostMonitorPatchInterval;
		fp64 mp_HostMonitorMemoryInterval = CHostMonitor::mc_DefaultHostMonitorMemoryInterval;

		TCActor<CHostMonitor> mp_HostMonitor;
		CStr mp_AppliedHostMonitorConfig;                                                             /// Configuration of the agent host monitor, set when its initialization starts.
		TCOptional<CStr> mp_PendingHostMonitorConfig;                                                 /// A replacement configuration waits until patching ends.
		uint64 mp_iPendingHostMonitorConfigRequest = 0;                                               /// The request of mp_PendingHostMonitorConfig.
		uint64 mp_iHostMonitorConfigRequest = 0;                                                      /// The newest configuration request from the host; older ones are dropped.
		uint64 mp_iHostMonitorConfigRequestOfMonitor = 0;                                             /// The request whose configuration the monitor applies; patching waits for newer ones.
		CSequencer mp_HostMonitorConfigureSequencer{"AppManagerActor HostMonitorConfigureSequencer"}; /// Serializes agent host monitor replacements.
		CSequencer mp_OSDependenciesSequencer{"AppManagerActor OSDependencies"};                      /// Package managers hold exclusive locks. Serialize dependency installs with patching.
		CActorSubscription mp_PatchingOSDependenciesSequence;                                         /// Holds the package-manager turn for the duration of automatic patching.
		umint mp_HostMonitorGeneration = 0;                                                           /// In-flight callbacks from a replaced monitor abandon their results.
		TCSet<CStr> mp_InstalledOSDependenciesFingerprints;                                           /// The set is scoped to this process.
		TCMap<uint64, TCActor<CProcessLaunchActor>> mp_LaunchesEndedAtShutdown;                       /// Shutdown terminates the process trees of these launches.
		uint64 mp_iLaunchEndedAtShutdown = 0;
		TCMap<uint64, TCActor<CProcessLaunchActor>> mp_ShortCommandLaunches;                          /// Shutdown terminates the process trees of these after its force-stops.
		uint64 mp_iShortCommandLaunch = 0;
		bool mp_bLaunchesEndedAtShutdown = false;                                                     /// Launches that shutdown or a destroy ends are refused.
		TCMap<uint64, TCPromise<void>> mp_AppStartResultWaits;                                        /// Shutdown ends these waits.
		uint64 mp_iAppStartResultWait = 0;
		NTime::CStopwatch mp_ShutdownStopwatch;                                                       /// Started by fp_StopApp, or fp_Destroy without it, for the kill-hosts timeout budget
		TCSharedPointer<NAtomic::TCAtomic<bool>> mp_pAbortFileReplacements = fg_Construct(false);     /// Shutdown sets it at its graceful deadline to end file replacements and deletions.
		CActorSubscription mp_MainDirectoryMonitorSubscription;
		CActorSubscription mp_EnvironmentDataRootMonitorSubscription;                                 /// Monitors the environment-managed application storage volume when present.
		CActorSubscription mp_MainConfigFileMonitorSubscription;
		CStr mp_OsName;

		CDistributedAppSensorReporter::CSensorReporter mp_EncryptionSensorReporter;
		CSequencer mp_EncryptionSensorReporterSequencer{"EncryptionSensorReporter"};
		TCOptional<CDistributedAppSensorReporter::CStatus> mp_LastEncryptionReporterSensorStatus;

		CActorSubscription mp_RebootScheduleTimerSubscrption;
		bool mp_bRebooting = false;
		bool mp_bRebootScheduled = false;

		CStr mp_LastPreventRebootDescription;
		TCMap<CDistributedAppSensorReporter::CSensorInfoKey, CSensorRebootWatch> mp_SensorRebootPreventionWatch;
		/// Indexes the watches in mp_SensorRebootPreventionWatch by application.
		TCMap<CStr, TCSet<CDistributedAppSensorReporter::CSensorInfoKey>> mp_SensorRebootPreventionWatchByApplication;
		TCMap<CStr, TCMap<CStr, CSensorRebootPreventionCounts>> mp_SensorRebootPreventionCounts; /// Counts watches per flag, application and reporting host ID.
		CSequencer mp_SensorRebootPreventionWatchSequencer{"AppManagerActor SensorRebootPreventionWatchSequencer"};
		CActorSubscription mp_SensorRebootPreventionTimerSubscription;
	};

	CStr fg_ConcatOutput(CStr const &_StdOut, CStr const &_StdErr);

	bool fg_AppManager_PathsOverlap(CStr const &_Left, CStr const &_Right);

#ifdef DPlatformFamily_macOS
	CEJsonSorted fg_AppManager_BuildVMWindowConfig(NVirtualization::CVirtualMachineConfig const &_Config, CStr const &_Backend, CStr const &_Title);
	NVirtualization::CVirtualMachineConfig fg_AppManager_ParseVMWindowConfig(CEJsonSorted const &_Params, NVirtualization::EVirtualizationBackend &o_Backend, CStr &o_Title);
	TCFuture<CEJsonSorted> fg_AppManager_HandleEnvironmentWindowRequest(CEJsonSorted _Params, CEJsonSorted _Request, NStorage::TCSharedPointer<CRunLoop> _pRunLoop);

	uint32 fg_AppManager_RunVMWindowHost(CStr const &_ConfigPath);
#endif
}

#include "Malterlib_Cloud_App_AppManager.hpp"
