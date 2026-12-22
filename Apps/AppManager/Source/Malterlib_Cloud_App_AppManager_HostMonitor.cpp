// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CAppManagerActor::CHostMonitorController::CHostMonitorController(CAppManagerActor *_pThis)
		: mp_pThis(_pThis)
	{
	}

	// Command-line intervals override the configuration file. A zero disk interval disables path registration even if the shared timer still invokes the disk update routine.
	void CAppManagerActor::CHostMonitorController::f_ReadIntervals(CEJsonSorted const &_Params)
	{
		auto fReadInterval = [&](CStr const &_Name, fp64 _Default, fp64 _Minimum) -> fp64
			{
				fp64 Interval;
				if (auto *pValue = _Params.f_GetMember(_Name))
					Interval = pValue->f_Float();
				else
					Interval = mp_pThis->mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue(_Name, _Default).f_Float();

				DMibFastCheck(!Interval.f_IsInvalid());
				if (Interval == 0.0 || Interval >= _Minimum)
					return Interval;

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Raised {} to the minimum supported interval of {} seconds", _Name, _Minimum);

				return _Minimum;
			}
		;

		mp_Interval = fReadInterval("HostMonitorInterval", CHostMonitor::mc_DefaultHostMonitorInterval, CHostMonitor::mc_MinimumHostMonitorInterval);
		mp_PatchInterval = fReadInterval("HostMonitorPatchInterval", CHostMonitor::mc_DefaultHostMonitorPatchInterval, CHostMonitor::mc_MinimumHostMonitorPatchInterval);
		mp_MemoryInterval = fReadInterval("HostMonitorMemoryInterval", CHostMonitor::mc_DefaultHostMonitorMemoryInterval, CHostMonitor::mc_MinimumHostMonitorMemoryInterval);
	}

	TCActor<CHostMonitor> const &CAppManagerActor::CHostMonitorController::f_Monitor() const
	{
		return mp_Monitor;
	}

	CStr const &CAppManagerActor::CHostMonitorController::f_OsName() const
	{
		return mp_OsName;
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_Start(CEJsonSorted _AutoUpdateConfig)
	{
		mp_Monitor = fg_Construct(mp_pThis->mp_SensorStore, mp_pThis->mp_LogStore, mp_pThis->mp_DatabaseActor, mp_pThis->mp_LogMetadata, mp_pThis->mp_SensorMetadata);

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return mp_pThis->fp_CheckStartupAborted();
				}
			)
		;

		auto InitResult = co_await mp_Monitor(&CHostMonitor::f_Init, fp_MakeConfig(_AutoUpdateConfig));
		mp_OsName = InitResult.m_OsName;

		co_await fp_MonitorPaths();

		co_return {};
	}

	CHostMonitor::CConfig CAppManagerActor::CHostMonitorController::fp_MakeConfig(CEJsonSorted const &_AutoUpdateConfig)
	{
		CHostMonitor::EInitFlag Flags = CHostMonitor::EInitFlag_None;

		if (mp_pThis->mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("MonitorAllMounts", false).f_Boolean())
			Flags |= CHostMonitor::EInitFlag_MonitorAllMounts;

		CHostMonitor::CConfig Config
			{
				.m_Flags = Flags
				, .m_Interval = mp_Interval
				, .m_PatchInterval = mp_PatchInterval
				, .m_MemoryInterval = mp_MemoryInterval
			}
		;

		if (_AutoUpdateConfig.f_IsObject())
		{
			if (_AutoUpdateConfig.f_GetMemberValue("NormalUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates;

			if (_AutoUpdateConfig.f_GetMemberValue("SecurityUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates;

			if (_AutoUpdateConfig.f_GetMemberValue("AutomaticReboot", false).f_Boolean())
			{
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_AutomaticReboot;
				Config.m_fOnRebootNeeded = fp_RebootNeededFunctor(_AutoUpdateConfig);
			}
		}

		Config.m_fOnPatchingChanged = g_ActorFunctor / [this](bool _bPatching) -> TCFuture<void>
			{
				co_return co_await fp_OnPatchingChanged(_bPatching);
			}
		;

		Config.m_fCheckPatchingAdmitted = g_ActorFunctor / [this]() -> TCFuture<void>
			{
				co_return co_await fp_CheckPatchingAdmitted();
			}
		;

		return Config;
	}

	// Package managers hold exclusive locks. Serialize dependency installs with patching.
	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_OnPatchingChanged(bool _bPatching)
	{
		if (_bPatching)
		{
			auto Sequence = co_await mp_pThis->mp_OSDependencyInstaller(&COSDependencyInstallerActor::f_TakePackageManagerTurn);

			if (mp_pThis->mp_State.m_bStoppingApp)
			{
				co_await Sequence->f_Destroy();
				co_return DMibErrorInstance("The AppManager is shutting down");
			}

			mp_PackageManagerTurn = fg_Move(Sequence);
		}
		else if (mp_PackageManagerTurn)
			co_await fg_Exchange(mp_PackageManagerTurn, nullptr)->f_Destroy();

		co_return {};
	}

	// Shutdown ends the patching, so no repair, upgrade or removal of packages starts once the shutdown of the distributed app began
	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_CheckPatchingAdmitted()
	{
		if (mp_pThis->mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_MonitorPaths()
	{
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return mp_pThis->fp_CheckStartupAborted();
				}
			)
		;

		{
			CHostMonitor::CMonitorPathOptions PathOptions;
			PathOptions.m_Path = mp_pThis->mp_State.m_RootDirectory;

			auto MonitorResult = co_await mp_Monitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
			if (MonitorResult)
				mp_MainDirectoryMonitorSubscription = fg_Move(*MonitorResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor main directory: {}", MonitorResult.f_GetExceptionStr());
		}

		{
			NConcurrency::CDistributedAppInterfaceServer::CConfigFiles ConfigFiles;

			auto const &ConfigFileName = mp_pThis->mp_State.m_ConfigDatabase.f_GetFileName();
			bool bYamlConfig = ConfigFileName.f_EndsWith(".yaml") || ConfigFileName.f_EndsWith(".yml");
			ConfigFiles.m_Files[ConfigFileName].m_Type
				= bYamlConfig ? NConcurrency::CDistributedAppInterfaceServer::EMonitorConfigType_Yaml : NConcurrency::CDistributedAppInterfaceServer::EMonitorConfigType_Json
			;

			auto ConfigResult = co_await mp_Monitor(&CHostMonitor::f_MonitorConfigs, fg_Move(ConfigFiles)).f_Wrap();
			if (ConfigResult)
				mp_MainConfigFileMonitorSubscription = fg_Move(*ConfigResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor config files: {}", ConfigResult.f_GetExceptionStr());
		}

		co_return {};
	}

	void CAppManagerActor::CHostMonitorController::f_EndPatching()
	{
		if (mp_Monitor)
			mp_Monitor(&CHostMonitor::f_EndPatching) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop host patching");
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_Destroy()
	{
		if (mp_MainDirectoryMonitorSubscription)
		{
			co_await fg_Exchange(mp_MainDirectoryMonitorSubscription, nullptr)->f_Destroy().f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop monitoring the main disk volume")
			;
		}

		if (mp_MainConfigFileMonitorSubscription)
		{
			co_await fg_Exchange(mp_MainConfigFileMonitorSubscription, nullptr)->f_Destroy().f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop monitoring the AppManager configuration file")
			;
		}

		if (mp_Monitor)
			co_await fg_Move(mp_Monitor).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy the host monitor");

		if (mp_PackageManagerTurn)
		{
			co_await fg_Exchange(mp_PackageManagerTurn, nullptr)->f_Destroy().f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the patching turn of the package manager")
			;
		}

		co_return {};
	}
}
