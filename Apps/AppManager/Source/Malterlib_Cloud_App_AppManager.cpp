// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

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

	CExceptionPointer CAppManagerActor::CUpdateApplicationState::f_CheckAbort()
	{
		if (m_pApplication->m_bDeleted)
			return DMibErrorInstance("Application has been deleted, aborting").f_ExceptionPointer();

		if (m_bCancel)
			return DMibErrorInstance("Update was cancelled").f_ExceptionPointer();

		if (m_bCancelOnAppManagerStop)
			return DMibErrorInstance("AppManager stopped").f_ExceptionPointer();

		return nullptr;
	}

	CAppManagerActor::CAppManagerActor()
		: CDistributedAppActor(CDistributedAppActor_Settings("AppManager").f_AuditCategory("Malterlib/Cloud/AppManager"))
	{
		mp_InitialStartupResultFuture = mp_InitialStartupResult.f_Future();
	}

	CAppManagerActor::~CAppManagerActor()
	{
		if (mp_InitialStartupResultFuture.f_IsValid())
			fg_Move(mp_InitialStartupResultFuture).f_DiscardResult();
	}

	void CAppManagerActor::fp_OnApplicationAdded(TCSharedPointer<CApplication> const &_pApplication)
	{
		CRemoteApplicationKey RemoteKey{_pApplication->m_Settings};

		if (mp_KnownRemoteApplications[RemoteKey](mp_State.m_HostID).f_WasCreated())
			fp_NewRemoteKnownApplication(RemoteKey, mp_State.m_HostID);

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
		co_await fp_InitHostMonitor();

		co_await fp_ReadState();

		co_await fp_RebootPrevention_WatchInitialSensors();

		co_await (fp_PublishAppInterface() + fp_SetupLimits());

		fp_InitApplications();
		fp_UpdateApplicationDependencies();

		CLogError LogError("Malterlib/Cloud/AppManager");

		fp_PublishCoordinationInterface() > LogError("Failed to publish coordination interface");
		fp_SubscribeCoordinationInterface() > LogError("Failed to subscribe to coordination interface");

		co_await (fp_SetupAppManagerInterfacePermissions() % "Failed to setup permissions");
		co_await (fp_PublishAppManagerInterface() % "Failed to publish app manager interface");

		co_await fp_SubscribeManagers();

		co_await (fp_SetupDatabaseCleanup() % "Failed to setup database cleanup");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StartApp(NEncoding::CEJsonSorted const _Params)
	{
		CStr Environment = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("Environment", "").f_String();

		if (Environment)
		{
			mp_SensorMetadata["Environment"] = Environment;
			mp_LogMetadata["Environment"] = Environment;
		}

		mp_bLogLaunchesToStdErr = _Params["LogLaunchesToStdErr"].f_Boolean();
		if (auto pValue = _Params.f_GetMember("HostMonitorInterval"))
			mp_HostMonitorInterval = pValue->f_Float();
		else
			mp_HostMonitorInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorInterval", mp_HostMonitorInterval).f_Float();

		DMibFastCheck(!mp_HostMonitorInterval.f_IsInvalid());
		if (mp_HostMonitorInterval != 0.0 && mp_HostMonitorInterval < CHostMonitor::mc_MinimumHostMonitorInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorInterval
					, mp_HostMonitorInterval
				)
			;
			mp_HostMonitorInterval = CHostMonitor::mc_MinimumHostMonitorInterval;
		}

		if (auto pValue = _Params.f_GetMember("HostMonitorPatchInterval"))
			mp_HostMonitorPatchInterval = pValue->f_Float();
		else
			mp_HostMonitorPatchInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorPatchInterval", mp_HostMonitorPatchInterval).f_Float();

		mp_bEnableApplicationStatusSensors = _Params["EnableApplicationStatusSensors"].f_Boolean();
		mp_bEnableEncryptionStatusSensors = _Params["EnableEncryptionStatusSensors"].f_Boolean();

		DMibFastCheck(!mp_HostMonitorPatchInterval.f_IsInvalid());
		if (mp_HostMonitorPatchInterval != 0.0 && mp_HostMonitorPatchInterval < CHostMonitor::mc_MinimumHostMonitorPatchInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorPatchInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorPatchInterval
					, mp_HostMonitorPatchInterval
				)
			;
			mp_HostMonitorPatchInterval = CHostMonitor::mc_MinimumHostMonitorPatchInterval;
		}

		if (auto pValue = _Params.f_GetMember("HostMonitorMemoryInterval"))
			mp_HostMonitorMemoryInterval = pValue->f_Float();
		else
			mp_HostMonitorMemoryInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorMemoryInterval", mp_HostMonitorMemoryInterval).f_Float();

		if (mp_HostMonitorMemoryInterval != 0.0 && mp_HostMonitorMemoryInterval < CHostMonitor::mc_MinimumHostMonitorMemoryInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorMemoryInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorMemoryInterval
					, mp_HostMonitorMemoryInterval
				)
			;
			mp_HostMonitorMemoryInterval = CHostMonitor::mc_MinimumHostMonitorMemoryInterval;
		}

		mp_AutoUpdateDelay = _Params["AutoUpdateDelay"].f_Float();

		mp_KnownPlatforms[DMalterlibCloudPlatform];

		auto InitResult = co_await fp_InitApp().f_Wrap();

		if (!InitResult)
			fp_InitialStartupFailed(InitResult.f_GetException());

		co_return fg_Move(InitResult);
	}
}

namespace NMib::NCloud
{
	TCActor<CDistributedAppActor> fg_ConstructApp_AppManager()
	{
		return fg_Construct<NAppManager::CAppManagerActor>();
	}
}
