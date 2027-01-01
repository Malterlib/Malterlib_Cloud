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

#include "Malterlib_Cloud_App_AppManagerApp.h"
#include "Malterlib_Cloud_App_AppManager_CoordinationInterface.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentInterface.h"
#include "Malterlib_Cloud_App_AppManager_OSDependencyInstaller.h"
#include "Malterlib_Cloud_App_AppManager_Shutdown.h"
#include "Environment/Malterlib_Cloud_App_AppManager_Environment.h"
#include "Environment/Malterlib_Cloud_App_AppManager_EnvironmentLease.h"
#include "Environment/Malterlib_Cloud_App_AppManager_EnvironmentSettings.h"
#include "EnvironmentTypes/Malterlib_Cloud_App_AppManager_AppleContainerSystem.h"
#include "EnvironmentTypes/Malterlib_Cloud_App_AppManager_ColimaSystem.h"
#include "EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentContainer.h"

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor : public CDistributedAppActor
	{
		CAppManagerActor();
		~CAppManagerActor();

		static constexpr double mc_DefaultAutoUpdateDelay = 15.0;
		static constexpr fp64 mc_DefaultRelaunchDelay = 10.0;
		static constexpr double mc_DefaultUpdateNotificationTimeout = 60.0;

	private:
		friend struct CEnvironment;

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

		struct CEnvironmentAgentRole;
		struct CEnvironmentManager;
		struct CPackageInstaller;
		struct CHostMonitorController;
		struct CRebootPreventionTracker;
		struct CUpdateNotifier;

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

		struct CApplication
		{
			CApplication(CStr const &_Name, CAppManagerActor *_pThis);

			void f_Clear();
			void f_ClearEnvironmentLaunch();
			void f_Delete();
			void f_AbortPendingLaunches();
			void f_ResolveLaunchStopWaits();

			TCFuture<uint32> f_Stop(EStopFlag _Flags);
			TCFuture<uint32> f_CloseEncryption(uint32 _Status);

			CStr f_GetDirectory() const;

			CActorSubscription f_SetInProgress(CStr const &_Description);

			bool f_NeedsEncryption() const;
			bool f_EncryptionOpened() const;
			bool f_EncryptionClosing() const;
			bool f_IsChildApp() const;
			CStr f_AgentDistributionPlatform() const;
			bool f_IsRemoving() const;
			bool f_IsParentRemoved() const;
			bool f_IsInProgress() const;
			CStr f_InProgressDescription() const;
			fp64 f_InProgressTime() const;
			TCFuture<void> f_InProgressWait();
			TCVector<TCSharedPointer<CApplication>> f_CountRemovalInDependents();
			bool f_IsStoppedByRemoval() const;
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

			CVersionManager::CVersionIDAndPlatform m_LastMigratedVersion; /// Supplies the previous version for scripts after a migration or initial install.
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
			/// The version whose download failed within the last seconds, which the checks after an operation skip meanwhile
			TCOptional<TCTuple<CVersionManager::CVersionIDAndPlatform, NTime::CTime, uint32>> m_FailedDownload;
			uint64 m_iFailedDownload = 0;
			bool m_bRetryFailedDownload = false;  /// A version manager offered a version since the last automatic update started.
			bool m_bUpdateHoldsReboot = false;    /// An update stopped the application and hasn't saved the new state yet.
			bool m_bDeleted = false;
			bool m_bForceRemoving = false;
			bool m_bStopClosesEncryption = false; /// The stop or forced removal owns the storage close.
			bool m_bStopped = false;
			bool m_bStopIncomplete = false;       /// A pending or failed stop may still leave the process running.
			bool m_bStopConfirmed = false;        /// The agent confirmed the stop, and no launch was sent since.
			bool m_bAutoStart = false;
			bool m_bAgentRestartPending = false;  /// Environments restart with this updated agent when the parent is available again.
			umint m_nPendingAutoLaunches = 0;     /// The part of mp_PendingAutoLaunches that a removal ends.
			bool m_bOperationInProgress = false;
			bool m_bEncryptionOpened = false;
			bool m_bClosingEncryption = false;    /// Blocks new starts of environments under this application and its children while its encrypted storage closes.
			bool m_bLaunching = false;
			bool m_bLaunched = false;
			bool m_bJustUpdated = false;
			bool m_bDistributedStartupFinished = false;
			bool m_bPendingStop = false;
			bool m_bAutoLaunchWaitsForStop = false;

			CDistributedAppSensorReporter::ESensorInfoFlag m_PreventRebootSensorFlags = CDistributedAppSensorReporter::ESensorInfoFlag::mc_None;
			CAppManagerGuestDeferral m_PreventRebootDeferral; /// Bounds reboot prevention requested by sensors in container and VM guests.
			umint m_nDependencyRemovals = 0;                  /// Counts removals of applications that this one depends on, directly or not.
			umint m_nForcedRemovals = 0;                      /// Forced removals that stop this application and are running.
			umint m_nGuestWaits = 0;                          /// Counts only steps waiting for a container or VM guest.

			CStr m_OperationInProgressDescription;
			CStopwatch m_OperationInProgressStopwatch;
			TCVector<TCPromise<void>> m_OnOperationInProgressFinished;

			TCVector<TCPromise<void>> m_OnRegisterDistributedApp;
			TCVector<TCPromise<void>> m_OnStartedDistributedApp;
			TCSharedPointer<TCPromise<void>> m_pEnvironmentStartupEnd; /// Set while a launch in an environment waits for the startup result.
			bool m_bEnvironmentLaunchFailed = false;                   /// The agent reported an error, such as an exit, or was lost since it confirmed the current launch.

			TCLinkedList<TCFunctionMutable<void (bool _bAborted)>> m_OnLaunchFinished;

			CStr m_LaunchStatus = "Not yet launched";
			CAppManagerInterface::EStatusSeverity m_LaunchStatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;
			CStr m_LastStdErr;
			CStr m_LastError;

			TCVariant<void, TCActor<CDistributedAppInterfaceLaunchActor>, TCActor<CDistributedAppInProcessActor>> m_ProcessLaunch;
			CActorSubscription m_ProcessLaunchSubscription;
			TCSharedPointer<TCAtomic<bool>> m_pDeletedFlag = fg_Construct(false); /// Mirrors m_bDeleted for cleanup on blocking actors.
			TCVector<TCPromise<void>> m_OnStops;
			TCVector<TCPromise<void>> m_OnLaunchStopWaitEnd;                      /// Launches that wait for a pending stop. A removal ends the waits as well.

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
			umint m_SubscribeSequence = 0;
		};

		struct CVersionManagerDownloadState
		{
			TCActor<CFileTransferReceive> m_DownloadVersionReceive;
			CActorSubscription m_Subscription;
			TCOptional<TCFuture<void>> m_ReceiveDestroy;  ///< The destroy of the receive actor that a shutdown or removal started, which the download waits for
			TCSharedPointer<CApplication> m_pApplication; ///< The updated application, null for an add.
		};

		struct CRunningUpdateProcess
		{
			TCSharedPointer<CApplication> m_pApplication;
			TCFunctionMovable<TCFuture<void> ()> m_fAbort; ///< Returns when the process has ended.
			bool m_bPostLaunch = false;                    ///< Can wait for the application, which the removal of a dependency stops.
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
			TCFuture<CVersionsAvailableForUpdate> f_GetAvailableVersionsOnPlatforms(CStr _Application, TCSet<CStr> _ExtraPlatforms);

			TCFuture<void> f_Add(CStr _Name, CApplicationAdd _Add, CApplicationSettings _Settings) override;
			TCFuture<void> f_Remove(CStr _Name, CApplicationRemove _Remove) override;
			TCFuture<void> f_RemoveInternal(CStr _Name, CApplicationRemove _Remove, bool _bForce);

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

		struct CAddApplicationParams
		{
			CStr m_Name;
			CApplicationSettings m_Settings;
			EApplicationSetting m_ChangedSettings = EApplicationSetting_None;
			TCFunction<void (CStr const &_Info)> m_fOnInfo;
			CStr m_FromLocalFile;
			TCOptional<CVersionManager::CVersionIDAndPlatform> m_Version;
			CCallingHostInfo m_CallingHostInfo;
			bool m_bForceOverwriteEncryption = false;
			bool m_bForceInstall = false;
			bool m_bSettingsFromVersionInfo = false;
		};

		struct CAddApplicationState
		{
			CAddApplicationParams m_Params;
			CDistributedAppAuditor m_Auditor;
			TCSharedPointer<CApplication> m_pApplication;
			CVersionManager::CVersionIDAndPlatform m_VersionID;
			CStr m_SourcePath;
			TCSharedPointer<CEnvironment> m_pRemoteStorageEnvironment; /// Null when the host manages the application files.
			TCSharedPointer<CEnvironment> m_pPendingInstallEnvironment;
			TCSharedPointer<CStr> m_pDownloadDirectory = fg_Construct();
			TCSharedPointer<bool> m_pDownloadSucceeded = fg_Construct(false);
			bool m_bNullApplication = false;
		};

		struct CUpdateApplicationState
		{
			CUpdateApplicationState() = default;
			CUpdateApplicationState(CUpdateApplicationState const &_Other) = delete;
			CUpdateApplicationState(CUpdateApplicationState &&_Other) = delete;

			CExceptionPointer f_CheckAbort();
			CExceptionPointer f_CheckAbortInstalled();
			bool f_ContinuesWithoutParent() const;
			bool f_IsParentReplaced() const;
			void f_SetFilesInstalled();
			void f_AbortStageTransfer();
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
			umint m_nStageEnvironmentStops = 0;                        /// Stop count at the start of staging, refreshed before dispatch to the agent.
			TCActor<CFileTransferSend> m_StageSend;                    /// Transfers staged files into the environment. Destroy it to abort an in-flight transfer.
			TCActorFunctorWithID<TCFuture<void> ()> m_fStageFinish;    /// Dropping the functor uncalled aborts an in-flight receive.
			TCSharedPointer<CApplicationSettings> m_pNewSettings;
			CStrSecure m_RunAsUserPassword;
			TCSet<CStr> m_AllowSourceExist;
			CAppManagerInterface::CVersionIDAndPlatform m_VersionID;
			CTime m_VersionTime;
			uint32 m_VersionRetrySequence = 0;
			TCSharedPointer<CVersionManager::CVersionInformation> m_pVersionInfo;
			TCSharedPointer<NTime::CStopwatch> m_pStopwatch;
			CTime m_StartUpdateTime;
			CStr m_UniqueUpdateID;
			CStr m_FailureHoldError;
			CStr m_ErrorScriptParameter;                               /// What the error script gets instead of the error of the update.
			TCVector<CStr> m_Files;
			CDistributedAppAuditor m_Auditor;
			bool m_bDryRun = false;
			bool m_bUpdateSettings = true;
			bool m_bUnencrypted = false;
			bool m_bCancel = false;
			bool m_bCancelOnAppManagerStop = false;
			bool m_bReplacingFiles = false;                            /// Began replacing the application files, so shutdown doesn't cancel the update.
			bool m_bPreUpdateScriptStarted = false;
			bool m_bFilesInstalled = false;                            /// The new files are in place with their permissions.
			bool m_bLaunchPostponed = false;                           /// The launch waits for an application that was removed.
			umint m_nLaunchDependencyRemovals = 0;                     /// CApplication::m_nDependencyRemovals when the update or its launch began.
			TCSharedPointer<CApplication> m_pInitialParent;            /// The parent application when the update started.
			bool m_bMigrationPending = false;                          /// The new files are installed, but the post-update script has not finished.
			bool m_bSetLastTried = false;
			bool m_bPendingSelfUpdate = false;                         /// Reports a self-update that a previous AppManager process installed.
			bool m_bReplacedSelfUpdateSource = false;
			bool m_bSuperseded = false;
			bool m_bBypassCoordination = false;
			bool m_bFailureRecorded = false;                           /// The failure is visible in application info while the error script still runs.
			bool m_bRefusedBeforeStop = false;
			bool m_bAutomatic = false;
		};

		struct CSelectedUpdateVersion
		{
			CAppManagerInterface::CVersionIDAndPlatform m_VersionID;
			CAppManagerInterface::CVersionInformation m_VersionInfo;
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

		struct CChangeSettingsParams
		{
			CStr m_Name;
			CApplicationSettings m_Settings;
			EApplicationSetting m_ChangedSettings = EApplicationSetting_None;
			TCFunction<void (CStr const &_Info)> m_fOnInfo;
			CCallingHostInfo m_CallingHostInfo;
			bool m_bUpdateFromVersionInfo = false;
			bool m_bForce = false;
		};

		struct CChangeSettingsState
		{
			CChangeSettingsParams m_Params;
			CDistributedAppAuditor m_Auditor;
			TCSharedPointer<CApplication> m_pApplication;
			CApplicationSettings m_NewSettings;
			EApplicationSetting m_ChangedSettings = EApplicationSetting_None;
		};

		struct CInstalledVersion
		{
			CVersionManager::CVersionIDAndPlatform m_Version;
			CVersionManager::CVersionInformation m_Info;
		};

		struct CFailedUpdateAttempt
		{
			EUpdateStage m_FailureStage = EUpdateStage::EUpdateStage_None;
			CTime m_VersionTime;
			uint32 m_VersionRetrySequence = 0;
			CStr m_Error;
		};

		struct CLaunchState
		{
			COnScopeExitShared m_Cleanup; /// Releases the launch slot and lets the next queued launch proceed.
		};

		struct CProcessLaunchState
		{
			TCSharedPointer<CLaunchState> m_pLaunch;
			TCPromise<CAppLaunchResult> m_Launched; /// Owned by launcher callbacks and their waits so dropping them without a result fails the launch.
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
			bool m_bVersionFromInstalled = false;
		};

		enum class ERebootResult : uint32
		{
			mc_NotSupported
			, mc_Scheduled
			, mc_AlreadyScheduled
		};

		struct CPackageMetadata
		{
			CStr m_VersionInfo; /// The contents of VersionInfo.json.
			CTime m_Time;
		};

		struct CPackageVersionInfo
		{
			CVersionManager::CVersionIDAndPlatform m_VersionID;
			CVersionManager::CVersionInformation m_VersionInfo;
			CStr m_Application;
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

		CExceptionPointer fp_CheckStartupAborted();
		TCFuture<void> fp_SubscribeManagers();
		TCFuture<void> fp_InitApp();

		TCFuture<void> fp_InitSensor();
		TCFuture<void> fp_InitLog();
		TCFuture<CActorSubscription> fp_AdmitOSDependencyInstall();
		TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fp_LaunchSimpleEndedAtShutdown(CProcessLaunchActor::CSimpleLaunch _Launch);
		auto fp_LaunchForApplication(CProcessLaunchActor::CSimpleLaunch _Launch, TCSharedPointer<CApplication> _pApplication) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>;

		void fp_CreateSystemActors();
		TCFuture<void> fp_StartApp(NEncoding::CEJsonSorted const _Params) override;
		TCFuture<void> fp_StopApplicationsAtShutdown(TCVector<TCSharedPointer<CApplication>> _Applications);
		TCFuture<void> fp_StopApp() override;
		void fp_StopApp_EndWork();
		TCSet<CStr> fp_StopApp_FindUpdatingApplications();
		TCFuture<void> fp_StopApp_DestroyInterfaces();
		TCFuture<void> fp_Destroy() override;
		TCFuture<void> fp_Destroy_AbortStages();
		TCFuture<void> fp_Destroy_ForceStop();
		static TCFuture<void> fsp_DestroyLaunch(TCActor<CProcessLaunchActor> _Launch);
		TCFuture<void> fp_PauseReporting();
		TCFuture<void> fp_ReadState();
		static void fsp_ReadApplicationSettings(CEJsonSortedYaml &o_Json, CApplicationSettings &o_Settings);
		static void fsp_ReadBackupSettings(CEJsonSortedYaml &o_Json, CApplicationSettings &o_Settings);
		static auto fsp_BackupSettingsToJson(CApplicationSettings const &_Settings) -> CEJsonSortedYaml;
		static void fsp_ReadApplicationVersions(CEJsonSortedYaml &o_Json, CApplication &o_Application, CPendingSelfupdate &o_PendingSelfUpdate);
		static void fsp_ReadMigratedVersion(CEJsonSortedYaml &o_Json, CApplication &o_Application, CPendingSelfupdate const &_PendingSelfUpdate);
		static void fsp_ReadApplicationState(CEJsonSortedYaml &o_Json, CApplication &o_Application);
		bool fp_AddOwnHostToKnownRemoteApplications(CApplicationSettings const &_Settings);
		bool fp_ReadKnownRemoteApplications();
		void fp_InitApplications();
		void fp_OnApplicationAdded(TCSharedPointer<CApplication> const &_pApplication);

		TCFuture<CActorSubscription> fp_SetInProgressWithWait(TCSharedPointer<CApplication> _pApplication, CStr _Description);
		void fp_ReportInProgress(TCSharedPointer<CCommandLineControl> const &_pCommandLine, CStr const &_ApplicationName);

		TCFuture<uint32> fp_StopApplication(TCSharedPointer<CApplication> _pApplication, EStopFlag _Flags);
		void fp_StopApplication_Finish(TCSharedPointer<CApplication> const &_pApplication, bool _bSuccessful);
		TCFuture<void> fp_StopApplication_StopDependents(TCSharedPointer<CApplication> _pApplication, TCFuture<void> _SaveState);
		TCFuture<void> fp_PreStopApplication(TCSharedPointer<CApplication> _pApplication);
		TCFuture<uint32> fp_StopApplication_InEnvironment(TCSharedPointer<CApplication> _pApplication);
		TCFuture<uint32> fp_StopApplication_Process(TCSharedPointer<CApplication> _pApplication);

		TCFuture<CAppLaunchResult> fp_LaunchApp(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption);
		TCFuture<CAppLaunchResult> fp_LaunchAppInternal(TCSharedPointer<CApplication> _pApplication, bool _bOpenEncryption);
		void fp_OnLaunchFailed(TCSharedPointer<CApplication> const &_pApplication, CStr const &_Error);
		TCFuture<void> fp_LaunchApp_InstallOSDependencies(TCSharedPointer<CApplication> _pApplication);
#ifdef DPlatformFamily_Linux
		TCFuture<void> fp_LaunchApp_GrantLowPortExecutables(TCSharedPointer<CApplication> _pApplication);
		static auto fsp_GrantLowPortExecutables(CStr const &_Directory, TCMap<CStr, CStr> const &_ToGrant) -> TCMap<CStr, CStr>;
#endif
		auto fp_LaunchApp_InEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>;

		auto fp_LaunchSelfUpdateSource(TCSharedPointer<CApplication> _pApplication) -> TCFuture<CAppLaunchResult>;
		TCFuture<void> fp_LaunchSelfUpdateSource_DropReplacedUpdate(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> fp_LaunchSelfUpdateSource_ReportWithoutRestart(TCSharedPointer<CApplication> _pApplication);
		void fp_MoveSelfUpdateRecord(CStr const &_Name, CStr const &_From, CStr const &_To);

		auto fp_LaunchInProcess(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>;
		auto fp_LaunchProcess(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CLaunchState> _pState) -> TCFuture<CAppLaunchResult>;
		auto fp_MakeProcessLaunch(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState) -> CProcessLaunchActor::CLaunch;
		void fp_OnProcessStateChanged
			(
				TCSharedPointer<CApplication> const &_pApplication
				, TCSharedPointer<CProcessLaunchState> const &_pState
				, CProcessLaunchStateChangeVariant const &_State
			)
		;
		void fp_OnProcessLaunched(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState);
		void fp_OnProcessExited(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState, uint32 _ExitStatus);
		void fp_OnApplicationRegistered(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState, TCAsyncResult<void> const &_Result);
		CStr fp_OnDistributedStartupFinished(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CLaunchState> const &_pState, TCAsyncResult<void> const &_Result);
		void fp_OnLaunchError(TCSharedPointer<CApplication> const &_pApplication, TCSharedPointer<CProcessLaunchState> const &_pState, CStr const &_Error);
		TCFuture<void> fp_OnApplicationTicketGranted(TCSharedPointer<CApplication> _pApplication, CStr _HostID);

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
				, NAtomic::TCAtomic<bool> const *_pAbort
			)
			-> TCMap<CStr, CStr>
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
		auto fp_RunBashScript
			(
				CAppManagerEnvironmentInterface::CEnvironmentScript _Script
				, NStr::CStrSecure _RunAsUserPassword = {}
				, fp64 _Timeout = 0.0
				, TCSharedPointer<CApplication> _pApplication = nullptr
				, bool _bPostLaunch = false
			)
			-> TCFuture<void>
		;
		TCFuture<bool> fp_SelfUpdate(TCSharedPointer<CApplication> _pApplication);
		TCFuture<ERebootResult> fp_Reboot(bool _bErrorOnPreventReboot);
		bool fp_RebootRefusesGuestWork() const;
		bool fp_RebootRefusesUpdate(CApplication const &_Application) const;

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
		void fp_BuildCommandLine_EnvironmentSettings(CDistributedAppCommandLineSpecification::CSection &o_Section);
		void fp_BuildCommandLine_EnvironmentOperations(CDistributedAppCommandLineSpecification::CSection &o_Section);
		void fp_BuildCommandLine_VirtualMachines(CDistributedAppCommandLineSpecification::CSection &o_Section);
		void fp_BuildCommandLine_VMImages(CDistributedAppCommandLineSpecification::CSection &o_Section);

		TCFuture<bool> fp_CommandLineProgress(NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine, bool _bConnected, CStr _Output, bool _bError);
		TCFuture<void> fp_EnsureOSDependencies(TCSharedPointer<CApplication> _pApplication);
		void fp_AbortPendingDistributedAppWaits(CApplication &_Application, CStr const &_Error);
		TCFuture<void> fp_WaitForApplicationRegistration(CApplication &_Application);
		TCFuture<void> fp_WaitForApplicationStartResult(TCSharedPointer<CApplication> const &_pApplication);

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
		CStr fp_GetVMImageBaseDirectory(CStr const &_ParentApplication, CStr &o_Error);
#ifdef DPlatformFamily_macOS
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

		auto fp_AddApplication(CAddApplicationParams _Params) -> TCFuture<void>;
		TCFuture<void> fp_AddApplication_CheckPermissions(TCSharedPointer<CAddApplicationState> _pState);
		TCFuture<void> fp_AddApplication_SelectVersion(TCSharedPointer<CAddApplicationState> _pState);
		TCFuture<void> fp_AddApplication_ReadLocalPackage(TCSharedPointer<CAddApplicationState> _pState);
		TCFuture<void> fp_AddApplication_SetUpEncryptionBeforeDownload(TCSharedPointer<CAddApplicationState> _pState);
		TCFuture<void> fp_AddApplication_Download(TCSharedPointer<CAddApplicationState> _pState);
		auto fp_AddApplication_ReserveInstall(TCSharedPointer<CAddApplicationState> _pState) -> TCFuture<CEnvironmentLease>;
		TCFuture<TCVector<CStr>> fp_AddApplication_InstallInEnvironment(TCSharedPointer<CAddApplicationState> _pState);
		TCFuture<TCVector<CStr>> fp_AddApplication_UnpackForEnvironment(TCSharedPointer<CAddApplicationState> _pState, CStr _UnpackRoot, CStr _UnpackDirectory);
		TCFuture<TCVector<CStr>> fp_AddApplication_InstallOnHost(TCSharedPointer<CAddApplicationState> _pState);
		void fp_AddApplication_ApplyVersion(CAddApplicationState &_State, CVersionManager::CVersionIDAndPlatform const &_VersionID, CVersionManager::CVersionInformation const &_VersionInfo);
		static void fsp_CleanUpStagingDirectory(CStr const &_Directory, bool _bOwnsRoot);
		static void fsp_CleanUpArchiveUnpack(CStr const &_UnpackRoot, CStr const &_UnpackName, NAtomic::TCAtomic<bool> const *_pAbort);
		bool fp_ApplicationExistsInState(CStr const &_Name) const;
		CStr fp_FindApplicationSharingDirectory(CApplication const &_Application);
		void fp_SubscribeAddedAgentDistribution(CApplication const &_Application);

		auto fp_ChangeApplicationSettings(CChangeSettingsParams _Params) -> TCFuture<void>;
		TCFuture<void> fp_ChangeSettings_CheckPermissions(TCSharedPointer<CChangeSettingsState> _pState);
		TCFuture<void> fp_ChangeSettings_FindChanges(TCSharedPointer<CChangeSettingsState> _pState);
		CStr fp_ChangeSettings_CheckStorage(CChangeSettingsState const &_State);
		TCFuture<void> fp_ChangeSettings_ApplyWithoutRestart(TCSharedPointer<CChangeSettingsState> _pState);
		TCFuture<void> fp_ChangeSettings_StopAndApply(TCSharedPointer<CChangeSettingsState> _pState);
		TCFuture<void> fp_ChangeSettings_SaveAndUpdateFiles(TCSharedPointer<CChangeSettingsState> _pState);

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

		TCFuture<void> fp_UpdateApplication_CheckPermissions(CStr _Name, CCallingHostInfo _CallingHostInfo, CDistributedAppAuditor _Auditor);
		auto fp_UpdateApplication_SelectVersion
			(
				TCSharedPointer<CApplication> _pApplication
				, CAppManagerInterface::CApplicationUpdate _Update
				, CVersionManager::CVersionInformation _VersionInfo
				, CDistributedAppAuditor _Auditor
			)
			-> TCFuture<CSelectedUpdateVersion>
		;
		TCFuture<void> fp_UpdateApplication_RunErrorScript(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, CStr _Error);
		TCFuture<void> fp_UpdateApplicationRunProcess(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<CVersionManager::CVersionInformation> fp_UpdateApplication_ReadPackageVersion(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<CVersionManager::CVersionInformation> fp_UpdateApplication_Download(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
		TCFuture<void> fp_UpdateApplication_MakeNewSettings(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState);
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
		static void fsp_SetApplicationDirectoryAttributes(CStr const &_Directory);
		static CStr fsp_FindPackageArchive(CStr const &_Source);
		static void fsp_GiveOwnerAccessToDirectories(CStr const &_Directory, NAtomic::TCAtomic<bool> const *_pAbort);
		auto fp_PreparePackageSource
			(
				CStr _Source
				, CStr _ArchiveDestination
				, CStr _ApplicationName
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, TCSharedPointer<CApplication> _pUpdatedApplication
			)
			-> TCFuture<CStr>
		;
		static TCFuture<void> fsp_TerminateLaunch(TCActor<CProcessLaunchActor> _Launch);
		COnScopeExitShared fp_RegisterEncryptionClose(CStr const &_Name);
		TCFuture<void> fp_ChangeEncryption(TCSharedPointer<CApplication> _pApplication, EEncryptOperation _Operation, bool _bForceOverwrite);
#ifdef DPlatformFamily_Linux
		static bool fsp_EnvironmentMountsDirectory(CEnvironment const &_Environment, CStr const &_Directory);
		TCFuture<void> fp_CloseEncryption_ReleaseStorage(TCSharedPointer<CApplication> _pApplication);
		auto fp_GetEncryptionScriptEnvironment(CApplication const &_Application, EEncryptOperation _Operation, bool _bForceOverwrite) -> TCMap<CStr, CStr>;
#endif

		CStr fp_GetApplicationStopErrors(TCAsyncResult<uint32> const &_Result, CStr const &_Name);
		TCFuture<void> fp_KeyManagersUpdated();

		TCFuture<void> fp_VersionManagerResubscribeAll();
		TCFuture<void> fp_VersionManagerSubscribePlatforms(TCSet<CStr> _Platforms);
		TCFuture<void> fp_VersionManagerSubscribe(TCDistributedActor<CVersionManager> _VersionManager);
		TCFuture<void> fp_VersionManagerAdded(TCDistributedActor<CVersionManager> _VersionManager, CTrustedActorInfo _Info);
		void fp_VersionManagerRemoved(TCWeakDistributedActor<CActor> const &_VersionManager);

		auto fp_StartVersionDownload(TCDistributedActor<CVersionManager> _Manager, CVersionManager::CStartDownloadVersion _StartDownload)
			-> TCFuture<CVersionManager::CStartDownloadVersion::CResult>
		;
		auto fp_DownloadApplicationFromManager
			(
				TCDistributedActor<CVersionManager> _Manager
				, CStr _ApplicationName
				, CVersionManager::CVersionIDAndPlatform _VersionID
				, CStr _DestinationDir
				, TCSharedPointer<CApplication> _pApplication
			)
			-> TCFuture<CVersionManager::CVersionInformation>
		;

		auto fp_DownloadApplication(CStr _ApplicationName, CVersionManager::CVersionIDAndPlatform _VersionID, CStr _DestinationDir, TCSharedPointer<CApplication> _pApplication)
			-> TCFuture<CVersionManager::CVersionInformation>
		;
		TCFuture<void> fp_AbortWorkOfRemovedApplications(TCVector<TCSharedPointer<CApplication>> _Stopped);

		auto fp_ReadPackageVersionInfo(CStr _Package, TCSet<CStr> _UpdateTags = {}, TCSharedPointer<CApplication> _pUpdatedApplication = nullptr) -> TCFuture<CPackageVersionInfo>;
		auto fp_ReadArchiveMetadata(CStr _Package, TCSharedPointer<CApplication> _pUpdatedApplication) -> TCFuture<CPackageMetadata>;
		static auto fsp_ReadDirectoryMetadata(CStr const &_Package) -> CPackageMetadata;
		static auto fsp_ParsePackageMetadata(CPackageMetadata const &_Metadata) -> CPackageVersionInfo;
		void fp_ApplyOfferedVersionInfo(CPackageVersionInfo &o_PackageInfo, TCSet<CStr> const &_UpdateTags) const;
		static auto fsp_HighestOfferedRetrySequence(CVersionManagerApplication const &_Application, CVersionManager::CVersionIDAndPlatform const &_VersionID, CTime const &_Time) -> uint32;

		void fp_AutoUpdate_Update(bool _bRetryFailedDownloads = true);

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
		bool fp_IsOtherUpdateRunning(CUpdateApplicationState const &_State);
		bool fp_IsRemovedSelfUpdateSource(CUpdateApplicationState const &_State);
		bool fp_RecordSupersededSelfUpdateFinished(CUpdateApplicationState const &_State, EUpdateStage _Stage, CInstalledVersion const &_Installed);
		bool fp_IsOtherAttemptRecorded(CUpdateApplicationState const &_State);
		TCFuture<void> fp_CoordinateUpdateStage(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, CAppManagerInterface::CUpdateNotification _Notification);
		void fp_RecordFailedUpdate(TCSharedPointerSupportWeak<CUpdateApplicationState> const &_pState, CStr const &_Message);
		void fp_KeepFailureHold(CUpdateApplicationState const &_State, CFailedUpdateAttempt &o_Attempt);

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
		bool fp_IsCoordinatingAppManager(CRemoteAppManager const &_AppManager) const;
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
		bool fp_UpdateLostParent(CApplication const &_Application);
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

		static constexpr uint32 mcp_CurrentAppMangerVersion = 0x101;

		static constexpr fp64 mcp_EnvironmentScriptTimeout = 60.0 * 60.0;

		// These names are reserved in the directory of an application. Backups, self-updates and packages for guests leave them out at any depth, since
		// a child application can have such a directory too.
		static constexpr ch8 const *mcp_pEnvironmentStorageDirectory = ".Environment";
		static constexpr ch8 const *mcp_pVMImagesDirectory = ".VMImages";

		static constexpr ch8 const *mcp_pArchiveUnpackDirectory = ".ArchiveUnpack";

#ifdef DPlatformFamily_Windows
		TCSharedPointer<CUniqueUserGroup> mp_pUniqueUserGroup = fg_Construct("C:/M", CDistributedAppActor::mp_State.m_RootDirectory);
#else
		TCSharedPointer<CUniqueUserGroup> mp_pUniqueUserGroup = fg_Construct("/M", CDistributedAppActor::mp_State.m_RootDirectory);
#endif
#ifdef DPlatformFamily_Windows
		TCMap<CStr, CStrSecure> mp_GeneratedRunAsPasswords; /// Passwords generated by updates for run-as accounts, which updates to the same account reuse.
#endif

		TCMap<CStr, TCSharedPointer<CApplication>> mp_Applications;
		TCUniquePointer<CEnvironmentAgentRole> mp_pEnvironmentAgent;               /// Only set when this AppManager runs as the agent of an environment.
		TCUniquePointer<CEnvironmentManager> mp_pEnvironmentManager;
		TCUniquePointer<CHostMonitorController> mp_pHostMonitor;
		TCUniquePointer<CRebootPreventionTracker> mp_pRebootPrevention;
		TCUniquePointer<CUpdateNotifier> mp_pUpdateNotifier;
		TCMap<CStr, TCSharedPointer<CApplication>> mp_AddingApplications;          /// Reserves the names of the applications that are being added
		TCMap<CStr, TCSharedPointer<CApplication>> mp_AddingApplicationsInStorage; /// Keeps the checked environment storage in use until the application add finishes.
		TCTrustedActorSubscription<CKeyManager> mp_KeyManagerSubscription;
		TCTrustedActorSubscription<CVersionManager> mp_VersionManagerSubscription;
		TCTrustedActorSubscription<CCloudManager> mp_CloudManagerSubscription;
		TCSet<CStr> mp_KnownPlatforms;
		TCSet<CStr> mp_SubscribingPlatforms;
		CSequencer mp_SubscribePlatformsSequencer{"AppManagerActor SubscribePlatforms"};

		fp32 mp_PauseReportingForSecondsAtShutdown = 60.0;

		bool mp_bPendingAutoUpdate = false;
		bool mp_bUpdatingLimits = false;
		bool mp_bUpdateLimitsAgain = false;
		bool mp_bLogLaunchesToStdErr = false;
		bool mp_bPendingSelfUpdateInProgress = false;
		bool mp_bEnableApplicationStatusSensors = true;
		bool mp_bEnableEncryptionStatusSensors = true;

		fp64 mp_AutoUpdateDelay = mc_DefaultAutoUpdateDelay;
		fp64 mp_RelaunchDelay = mc_DefaultRelaunchDelay; /// Seconds before an application or environment that failed to start, or ended by itself, is started again.
		TCOptional<fp64> mp_ShutdownTimeoutOverride;     /// Given --shutdown-timeout to pass through a standalone or debug self-update.

		TCActor<CDatabaseActor> mp_DatabaseActor;

		CStr mp_DatabaseUniqueKey;
		uint64 mp_LastUpdateSequence = 0;

		CActorSubscription mp_CleanupTimerSubscription;
		uint64 mp_RetentionDays = 0;

		DMibActorEntries(Owner) TCMap<CStr, CVersionManagerDownloadState> mp_Downloads;
		TCMap<uint64, CRunningUpdateProcess> mp_RunningUpdateProcesses;
		TCMap<CStr, TCMap<CStr, zmint>> mp_EncryptionCloses; /// Closes that are running, by the lower case name and the name of the application.
		uint64 mp_iRunningUpdateProcess = 0;

		TCMap<CStr, CVersionManagerApplication> mp_VersionManagerApplications;
		TCMap<TCDistributedActor<CVersionManager>, CVersionManagerState> mp_VersionManagers;

		TCMap<TCDistributedActor<CCloudManager>, CCloudManagerState> mp_CloudManagers;

		TCDistributedActorInstance<CDistributedAppInterfaceServerImplementation> mp_AppInterfaceServer;
		TCDistributedActorInstance<CAppManagerInterfaceImplementation> mp_AppManagerInterface;
		TCDistributedActorInstance<CAppManagerCoordinationInterfaceImplementation> mp_AppManagerCoordinationInterface;
		TCDistributedActorInstance<CAppManagerEnvironmentHostInterfaceImplementation> mp_EnvironmentHostInterface;
		umint mp_nOSDependencyInstalls = 0; /// OS dependency installations in progress, which defer reboots.

		CTrustedPermissionSubscription mp_Permissions;

		TCTrustedActorSubscription<CAppManagerCoordinationInterface> mp_RemoteAppManagers;

		TCMap<CStr, CChangeNotificationSubscription> mp_ChangeNotificationSubscriptions;
		CSequencer mp_ChangeNotificationsPermissionsChangedSequencer{"AppManagerActor ChangeNotificationsPermissionsChangedSequencer"};

		TCMap<CStr, CRemoteAppManager> mp_RemoteAppManagerState;
		TCAVLTree<&CRemoteAppManager::m_ByActorLink, CRemoteAppManager::CCompareActor> mp_RemoteAppManagerStateByActor;
		umint mp_iLastCoordinationSubscription = 0; /// Unique across hosts, since the state of a host can be removed and created again
		TCMap<CRemoteApplicationKey, TCSet<CStr>> mp_KnownRemoteApplications;
		TCSet<TCSharedPointerSupportWeak<COnAppUpdateInfoChange>> mp_OnAppUpdateInfoChange;

		TCSharedPointer<CCanDestroyTracker> mp_pCanDestroy = fg_Construct();
		CShutdownController mp_Shutdown;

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

		TCActor<COSDependencyInstallerActor> mp_OSDependencyInstaller;
		TCSharedPointer<NAtomic::TCAtomic<bool>> mp_pAbortFileReplacements = fg_Construct(false); /// Host file loops check this flag between entries.

		CDistributedAppSensorReporter::CSensorReporter mp_EncryptionSensorReporter;
		CSequencer mp_EncryptionSensorReporterSequencer{"EncryptionSensorReporter"};
		TCOptional<CDistributedAppSensorReporter::CStatus> mp_LastEncryptionReporterSensorStatus;

		bool mp_bRebooting = false;
		umint mp_nRebootsPastDeadline = 0; /// Reboots that no longer wait for guests, so work in environments that they would interrupt doesn't begin.
	};

	CStr fg_ConcatOutput(CStr const &_StdOut, CStr const &_StdErr);

	bool fg_AppManager_PathsOverlap(CStr const &_Left, CStr const &_Right);
}

#include "Environment/Malterlib_Cloud_App_AppManager_EnvironmentManager.h"
#include "EnvironmentAgent/Malterlib_Cloud_App_AppManager_EnvironmentAgent.h"
#include "Malterlib_Cloud_App_AppManager_HostMonitor.h"
#include "Malterlib_Cloud_App_AppManager_PackageInstaller.h"
#include "Malterlib_Cloud_App_AppManager_RebootPrevention.h"
#include "Malterlib_Cloud_App_AppManager_UpdateNotifier.h"
#include "Malterlib_Cloud_App_AppManager.hpp"
