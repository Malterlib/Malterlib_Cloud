// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>
#include <Mib/Daemon/Daemon>

#include "Malterlib_Cloud_App_AppManager.h"
#include "EnvironmentAgent/Malterlib_Cloud_App_AppManager_EnvironmentAgentDeployment.h"

namespace NMib::NCloud::NAppManager
{
	CAppManagerActor::CApplication::CApplication(CStr const &_Name, CAppManagerActor *_pThis)
		: m_Name(_Name)
		, m_pThis(_pThis)
	{
	}

	CStr const &CAppManagerActor::CVersionManagerApplication::f_GetApplicationName() const
	{
		return TCMap<CStr, CVersionManagerApplication>::fs_GetKey(*this);
	}

	TCDistributedActor<CVersionManager> const &CAppManagerActor::CVersionManagerState::f_GetManager() const
	{
		return TCMap<TCDistributedActor<CVersionManager>, CVersionManagerState>::fs_GetKey(*this);
	}

	TCDistributedActor<CCloudManager> const &CAppManagerActor::CCloudManagerState::f_GetManager() const
	{
		return TCMap<TCDistributedActor<CCloudManager>, CCloudManagerState>::fs_GetKey(*this);
	}

	CAppManagerActor::CRemoteApplicationKey::CRemoteApplicationKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo)
		: m_Group(_AppInfo.m_Group)
		, m_VersionManagerApplication(_AppInfo.m_VersionManagerApplication)
	{
	}

	CAppManagerActor::CRemoteApplicationKey::CRemoteApplicationKey(CApplicationSettings const &_Settings)
		: m_Group(_Settings.m_UpdateGroup)
		, m_VersionManagerApplication(_Settings.m_VersionManagerApplication)
	{
	}

	// Track known hosts only for keys that include a VersionManager application. Update-turn arbitration still uses keys with an empty version source.
	bool CAppManagerActor::CRemoteApplicationKey::f_TracksKnownHosts() const
	{
		return !m_VersionManagerApplication.f_IsEmpty();
	}

	CAppManagerActor::CRemoteApplicationWithTypeKey::CRemoteApplicationWithTypeKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo, bool _bBypassCoordination)
		: CRemoteApplicationKey(_AppInfo)
		, m_UpdateType(_bBypassCoordination ? EDistributedAppUpdateType_Independent : _AppInfo.m_UpdateType)
	{
	}

	CAppManagerActor::CRemoteApplicationWithTypeKey::CRemoteApplicationWithTypeKey(CApplication const &_Application, bool _bBypassCoordination)
		: CRemoteApplicationKey(_Application.m_Settings)
		, m_UpdateType(_Application.f_GetUpdateType(_bBypassCoordination))
	{
	}

	auto CAppManagerActor::CRemoteApplicationWithTypeKey::f_WithoutType() const -> CRemoteApplicationKey const &
	{
		return *this;
	}

	CStr const &CAppManagerActor::CRemoteAppManager::f_GetHostID() const
	{
		return TCMap<CStr, CRemoteAppManager>::fs_GetKey(*this);
	}

	// Ends both sides of the transfer into an environment. The update can still wait for the reply of the agent to the start of the transfer.
	void CAppManagerActor::CUpdateApplicationState::f_AbortStageTransfer()
	{
		if (!m_fStageFinish.f_IsEmpty())
			fg_Move(m_fStageFinish).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage finish functor");

		if (m_StageSend)
			fg_Move(m_StageSend).f_Destroy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage send");
	}

	CExceptionPointer CAppManagerActor::CUpdateApplicationState::f_CheckAbort()
	{
		if (m_pApplication->m_bDeleted)
			return DMibErrorInstance("Application has been deleted, aborting").f_ExceptionPointer();

		// A forced removal can close the parent's encrypted storage while a child operation is suspended. Refuse work that would resume
		// against its mount point.
		if (m_pApplication->f_IsChildApp() && !m_pApplication->m_pParentApplication)
			return DMibErrorInstance("The parent application has been deleted, aborting").f_ExceptionPointer();

		if (m_pApplication->m_bForceRemoving || (m_pApplication->m_pParentApplication && m_pApplication->m_pParentApplication->m_bForceRemoving))
			return DMibErrorInstance("The application is being removed, aborting").f_ExceptionPointer();

		// Files and migrated data are in the directory of the parent that was removed. If a parent is added again with other storage, its children
		// have to be installed again by hand.
		if ((!m_bFilesInstalled || m_bMigrationPending) && f_IsParentReplaced())
			return DMibErrorInstance("The parent application was replaced, aborting").f_ExceptionPointer();

		if (m_bCancel)
			return DMibErrorInstance("Update was cancelled").f_ExceptionPointer();

		// Let an update already replacing files save matching state if replacement completes during shutdown.
		if (m_bCancelOnAppManagerStop && !m_bReplacingFiles)
			return DMibErrorInstance("AppManager stopped").f_ExceptionPointer();

		return nullptr;
	}

	// Until the post-update script has run, the data does not match the new files
	void CAppManagerActor::CUpdateApplicationState::f_SetFilesInstalled()
	{
		auto &Settings = m_pNewSettings ? *m_pNewSettings : m_pApplication->m_Settings;

		m_bFilesInstalled = true;
		m_bMigrationPending = !Settings.m_UpdateScripts.f_GetScript(EUpdateScript_PostUpdate).f_IsEmpty();
	}

	bool CAppManagerActor::CUpdateApplicationState::f_IsParentReplaced() const
	{
		return m_pInitialParent && m_pApplication->m_pParentApplication && m_pApplication->m_pParentApplication != m_pInitialParent.f_Get();
	}

	// Removing the parent only postpones the launch of an installed and migrated version, but an update that was cancelled must still fail
	bool CAppManagerActor::CUpdateApplicationState::f_ContinuesWithoutParent() const
	{
		return !m_bCancel && m_pApplication->f_IsParentRemoved();
	}

	// Without a post-update script, an installed version is ready, and only its launch waits for a removed parent
	CExceptionPointer CAppManagerActor::CUpdateApplicationState::f_CheckAbortInstalled()
	{
		auto &Settings = m_pNewSettings ? *m_pNewSettings : m_pApplication->m_Settings;
		if (m_bFilesInstalled && f_ContinuesWithoutParent() && Settings.m_UpdateScripts.f_GetScript(EUpdateScript_PostUpdate).f_IsEmpty())
			return nullptr;

		return f_CheckAbort();
	}

	namespace
	{
		CDistributedAppActor_Settings fg_MakeAppManagerSettings()
		{
			auto Settings = CDistributedAppActor_Settings("AppManager").f_AuditCategory("Malterlib/Cloud/AppManager");

			if (fg_GetAgentDeploymentSettings().m_bEnvironmentAgent)
				fg_SetAgentAppSettings(Settings);

			return Settings;
		}
	}

	CAppManagerActor::CAppManagerActor()
		: CDistributedAppActor(fg_MakeAppManagerSettings())
		, mp_pEnvironmentManager(fg_Construct(this))
		, mp_pHostMonitor(fg_Construct(this))
		, mp_pRebootPrevention(fg_Construct(this))
		, mp_pUpdateNotifier(fg_Construct(this))
	{
		auto &Deployment = fg_GetAgentDeploymentSettings();
		if (Deployment.m_bEnvironmentAgent)
			mp_pEnvironmentAgent = fg_Construct(this, Deployment);

		// Use the host's application account names. Resolve their numeric IDs on the system running the agent.
		if (Deployment.m_UserGroupNameTransform)
			mp_pUniqueUserGroup->m_UserGroupNameTransform = *Deployment.m_UserGroupNameTransform;

		mp_InitialStartupResultFuture = mp_InitialStartupResult.f_Future();
	}

	CAppManagerActor::~CAppManagerActor()
	{
		if (mp_InitialStartupResultFuture.f_IsValid())
			fg_Move(mp_InitialStartupResultFuture).f_DiscardResult();
	}

	void CAppManagerActor::fp_OnApplicationAdded(TCSharedPointer<CApplication> const &_pApplication)
	{
		fp_AddKnownHost(CRemoteApplicationKey{_pApplication->m_Settings}, mp_State.m_HostID);

		fp_SendAppToRemoteAppManagers(_pApplication);
		fp_SendAppChange_AddedOrChanged(*_pApplication);

		if (_pApplication->f_IsChildApp())
			return; // Parent cannot have parents
		auto &NewApplication = *_pApplication;
		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_Settings.m_ParentApplication != NewApplication.m_Name)
				continue;
			Application.m_pParentApplication = &NewApplication;
			NewApplication.m_Children.f_Insert(Application);
		}
	}

	void CAppManagerActor::fp_InitApplications()
	{
		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (!Application.m_LastInstalledVersion.m_Platform.f_IsEmpty())
				mp_KnownPlatforms[Application.m_LastInstalledVersion.m_Platform];
			if (Application.f_IsChildApp())
			{
				auto *pParentApplication = mp_Applications.f_FindEqual(Application.m_Settings.m_ParentApplication);
				if (pParentApplication && !(*pParentApplication)->f_IsChildApp())
				{
					Application.m_pParentApplication = &**pParentApplication;
					Application.m_pParentApplication->m_Children.f_Insert(Application);
				}
			}
		}
	}

	void CAppManagerActor::fp_InitialStartupFailed(CExceptionPointer const &_pException)
	{
		if (mp_InitialStartupResult.f_IsSet())
			return;

		mp_InitialStartupResult.f_SetException(_pException);
	}

	TCFuture<void> CAppManagerActor::fp_KeyManagersUpdated()
	{
		fp_UpdateApplicationDependencies();
		co_return {};
	}

	CExceptionPointer CAppManagerActor::fp_CheckStartupAborted()
	{
		if (mp_State.m_bStoppingApp || f_IsDestroyed())
			return DMibErrorInstance("Startup aborted");

		return {};
	}

	TCFuture<void> CAppManagerActor::fp_SubscribeManagers()
	{
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return fp_CheckStartupAborted();
				}
			)
		;

		auto [KeySubscription, VersionSubscription, CloudSubscription] = co_await
			(
				mp_State.m_TrustManager->f_SubscribeTrustedActors<CKeyManager>()
				+ mp_State.m_TrustManager->f_SubscribeTrustedActors<CVersionManager>()
				+ mp_State.m_TrustManager->f_SubscribeTrustedActors<CCloudManager>()
			)
		;

		mp_KeyManagerSubscription = fg_Move(KeySubscription);
		co_await mp_KeyManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CKeyManager> _KeyManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_KeyManagersUpdated();
					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _KeyManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_KeyManagersUpdated();

					co_return {};
				}
			)
		;

		mp_VersionManagerSubscription = fg_Move(VersionSubscription);
		co_await mp_VersionManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CVersionManager> _VersionManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Version manager added {}", _ActorInfo.m_HostInfo);

					co_await fp_VersionManagerAdded(_VersionManager, _ActorInfo);

					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _VersionManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Version manager removed {}", _ActorInfo.m_HostInfo);

					fp_VersionManagerRemoved(_VersionManager);

					co_return {};
				}
			)
		;

		mp_CloudManagerSubscription = fg_Move(CloudSubscription);
		co_await mp_CloudManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CCloudManager> _CloudManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_CloudManagerAdded(_CloudManager, _ActorInfo);
					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _CloudManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_CloudManagerRemoved(_CloudManager).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to remove cloud manager");

					co_return {};
				}
				, "CloudManager"
				, "Failed to handle '{}' for cloud manager"
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_InitApp()
	{
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return fp_CheckStartupAborted();
				}
			)
		;

		co_await (fp_SetupDatabase() % "Failed to setup database");

		co_await fp_InitSensor();
		co_await fp_InitLog();

		if (mp_pEnvironmentAgent)
		{
			co_await mp_pEnvironmentAgent->f_RemoveContainerRebootMarkers();
			co_await mp_pHostMonitor->f_CountRequestedEnvironmentRestart();
		}

		if (!mp_pEnvironmentAgent)
		{
			CEJsonSorted AutoUpdateConfig;
			if (auto pAutoUpdate = mp_State.m_ConfigDatabase.m_Data.f_GetMember("AutoUpdate", EJsonType_Object))
				AutoUpdateConfig = CEJsonSorted::fs_FromCompatible(*pAutoUpdate);

			co_await mp_pHostMonitor->f_Start(fg_Move(AutoUpdateConfig));
		}

		co_await fp_ReadState();

		if (!mp_pEnvironmentAgent)
			co_await mp_pRebootPrevention->f_WatchInitialSensors();

		// Environment agents leave host limits to their AppManager. On the host, startup calls fp_SetupLimits directly while publishing the interface.
		// A registration can start a second script through fp_UpdateLimits, and the startup script can write its earlier totals last.
		if (mp_pEnvironmentAgent)
			co_await fp_PublishAppInterface();
		else
			co_await (fp_PublishAppInterface() + fp_SetupLimits());

		co_await mp_pEnvironmentManager->f_KillStaleAgents();

		fp_InitApplications();
		fp_UpdateApplicationDependencies();

		CLogError LogError("Malterlib/Cloud/AppManager");

		if (!mp_pEnvironmentAgent)
		{
			fp_PublishCoordinationInterface() > LogError("Failed to publish coordination interface");
			fp_SubscribeCoordinationInterface() > LogError("Failed to subscribe to coordination interface");
		}

		co_await (fp_SetupAppManagerInterfacePermissions() % "Failed to setup permissions");
		co_await (fp_PublishAppManagerInterface() % "Failed to publish app manager interface");

		if (mp_pEnvironmentAgent)
		{
			co_await (mp_pEnvironmentAgent->f_RegisterWithHost() % "Failed to register with environment host");

			co_return {};
		}

		co_await (mp_EnvironmentHostInterface.f_Publish<CAppManagerEnvironmentHostInterface>(mp_State.m_DistributionManager, this) % "Failed to publish environment host interface");

		co_await fp_SubscribeManagers();

		co_await (fp_SetupDatabaseCleanup() % "Failed to setup database cleanup");

		mp_pEnvironmentManager->f_AutoStartEnvironmentsAtStartup();

		co_return {};
	}

	void CAppManagerActor::fp_CreateSystemActors()
	{
		mp_OSDependencyInstaller = fg_ConstructActor<COSDependencyInstallerActor>
			(
				COSDependencyInstallerActor::COptions
				{
					.m_WorkingDirectory = mp_State.m_RootDirectory
					, .m_Launcher = mp_Shutdown.f_Launcher()
					, .m_fAdmitInstall = g_ActorFunctor / [this]() -> TCFuture<CActorSubscription>
					{
						co_return co_await fp_AdmitOSDependencyInstall();
					}
				}
			)
		;

		mp_pEnvironmentManager->f_CreateContainerSystems();
	}

	TCFuture<void> CAppManagerActor::fp_StartApp(NEncoding::CEJsonSorted const _Params)
	{
		if (auto *pUserNameTransform = mp_State.m_ConfigDatabase.m_Data.f_GetMember("UserGroupNameTransform"))
		{
			if (!pUserNameTransform->f_IsString())
			{
				CExceptionPointer pException = DMibErrorInstance("UserGroupNameTransform in the configuration must be a string");
				fp_InitialStartupFailed(pException);
				co_return pException;
			}

			mp_pUniqueUserGroup->m_UserGroupNameTransform = pUserNameTransform->f_String();
		}

		fp_CreateSystemActors();

		CStr Environment = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("Environment", "").f_String();

		if (Environment)
		{
			mp_SensorMetadata["Environment"] = Environment;
			mp_LogMetadata["Environment"] = Environment;
		}

		mp_bLogLaunchesToStdErr = _Params["LogLaunchesToStdErr"].f_Boolean();
		mp_bEnableApplicationStatusSensors = _Params["EnableApplicationStatusSensors"].f_Boolean();
		mp_bEnableEncryptionStatusSensors = _Params["EnableEncryptionStatusSensors"].f_Boolean();

		mp_pHostMonitor->f_ReadIntervals(_Params);

		mp_AutoUpdateDelay = _Params["AutoUpdateDelay"].f_Float();
		mp_pUpdateNotifier->m_Timeout = _Params["UpdateNotificationTimeout"].f_Float();

		if (mp_pUpdateNotifier->m_Timeout.f_IsInvalid() || mp_pUpdateNotifier->m_Timeout < 0.001)
		{
			CExceptionPointer pException = DMibErrorInstance("--update-notification-timeout must be at least 0.001 seconds");
			fp_InitialStartupFailed(pException);
			co_return pException;
		}

		if (auto pValue = _Params.f_GetMember("RelaunchDelay"))
		{
			fp64 RelaunchDelay = pValue->f_Float();
			if (RelaunchDelay.f_IsInvalid() || RelaunchDelay < 0.001)
			{
				CExceptionPointer pException = DMibErrorInstance("--relaunch-delay must be at least 0.001 seconds");
				fp_InitialStartupFailed(pException);
				co_return pException;
			}

			mp_RelaunchDelay = RelaunchDelay;
		}

		if (auto pValue = _Params.f_GetMember("ShutdownTimeout"))
		{
			fp64 ShutdownTimeout = pValue->f_Float();
			if (ShutdownTimeout.f_IsInvalid() || ShutdownTimeout < 1.0)
			{
				CExceptionPointer pException = DMibErrorInstance("--shutdown-timeout must be at least 1 second");
				fp_InitialStartupFailed(pException);
				co_return pException;
			}

			mp_ShutdownTimeoutOverride = ShutdownTimeout;
			mp_Settings.m_KillHostsTimeoutOnShutdown = ShutdownTimeout;
		}
		else if (auto pValue = _Params.f_GetMember("Daemon_MaxShutdownTime"); pValue && pValue->f_Float() > 0.0)
		{
			// Only a daemon started by the service manager has the parameter
			mp_Settings.m_KillHostsTimeoutOnShutdown = fg_AppManager_ShutdownBudget(NDaemon::CDaemon::fs_EffectiveMaxShutdownTime(pValue->f_Float()));
		}

		mp_KnownPlatforms[DMalterlibCloudPlatform];

		auto InitResult = co_await fp_InitApp().f_Wrap();

		if (!InitResult)
			fp_InitialStartupFailed(InitResult.f_GetException());

		co_return fg_Move(InitResult);
	}

	TCFuture<void> CAppManagerActor::fp_WaitForApplicationRegistration(CApplication &_Application)
	{
		if (mp_Shutdown.f_IsShuttingDown())
		{
			TCPromise<void> Promise;
			return Promise <<= DMibErrorInstance("The AppManager is shutting down");
		}

		return _Application.m_OnRegisterDistributedApp.f_Insert().f_Future();
	}

	TCFuture<void> CAppManagerActor::fp_WaitForApplicationStartResult(TCSharedPointer<CApplication> const &_pApplication)
	{
		if (mp_Shutdown.f_IsShuttingDown())
		{
			TCPromise<void> Promise;
			return Promise <<= DMibErrorInstance("The AppManager is shutting down");
		}

		return mp_Shutdown.f_EndAtShutdown
			(
				_pApplication->m_AppInterface.f_CallActor(&CDistributedAppInterfaceClient::f_GetAppStartResult)()
				.f_Timeout(60.0 * 60.0, "Timed out waiting for application start result (1 hour)")
			)
		;
	}
}

namespace NMib::NCloud
{
	TCActor<CDistributedAppActor> fg_ConstructApp_AppManager()
	{
		return fg_Construct<NAppManager::CAppManagerActor>();
	}
}
