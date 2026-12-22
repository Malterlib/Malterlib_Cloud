// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/ActorSubscription>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::fp_InitHostMonitor()
	{
		mp_HostMonitor = fg_Construct(mp_SensorStore, mp_LogStore, mp_DatabaseActor, mp_LogMetadata, mp_SensorMetadata);

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					return fp_CheckStartupAborted();
				}
			)
		;

		CHostMonitor::EInitFlag Flags = CHostMonitor::EInitFlag_None;

		if (mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("MonitorAllMounts", false).f_Boolean())
			Flags |= CHostMonitor::EInitFlag_MonitorAllMounts;

		CHostMonitor::CConfig Config
			{
				.m_Flags = Flags
				, .m_Interval = mp_HostMonitorInterval
				, .m_PatchInterval = mp_HostMonitorPatchInterval
				, .m_MemoryInterval = mp_HostMonitorMemoryInterval
			}
		;

		if (auto pAutoUpdate = mp_State.m_ConfigDatabase.m_Data.f_GetMember("AutoUpdate", EJsonType_Object))
		{
			if (pAutoUpdate->f_GetMemberValue("NormalUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates;

			if (pAutoUpdate->f_GetMemberValue("SecurityUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates;

			if (pAutoUpdate->f_GetMemberValue("AutomaticReboot", false).f_Boolean())
			{
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_AutomaticReboot;
				Config.m_fOnRebootNeeded = fp_HostMonitorRebootNeededFunctor(CEJsonSorted::fs_FromCompatible(*pAutoUpdate));
			}
		}

		auto InitResult = co_await mp_HostMonitor(&CHostMonitor::f_Init, fg_Move(Config));
		mp_OsName = InitResult.m_OsName;

		{
			CHostMonitor::CMonitorPathOptions PathOptions;
			PathOptions.m_Path = mp_State.m_RootDirectory;

			auto MonitorResult = co_await mp_HostMonitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
			if (MonitorResult)
				mp_MainDirectoryMonitorSubscription = fg_Move(*MonitorResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor main directory: {}", MonitorResult.f_GetExceptionStr());
		}

		{
			NConcurrency::CDistributedAppInterfaceServer::CConfigFiles ConfigFiles;

			auto const &ConfigFileName = mp_State.m_ConfigDatabase.f_GetFileName();
			bool bYamlConfig = ConfigFileName.f_EndsWith(".yaml") || ConfigFileName.f_EndsWith(".yml");
			ConfigFiles.m_Files[ConfigFileName].m_Type
				= bYamlConfig ? NConcurrency::CDistributedAppInterfaceServer::EMonitorConfigType_Yaml : NConcurrency::CDistributedAppInterfaceServer::EMonitorConfigType_Json
			;

			auto ConfigResult = co_await mp_HostMonitor(&CHostMonitor::f_MonitorConfigs, fg_Move(ConfigFiles)).f_Wrap();
			if (ConfigResult)
				mp_MainConfigFileMonitorSubscription = fg_Move(*ConfigResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor config files: {}", ConfigResult.f_GetExceptionStr());
		}

		co_return {};
	}
}
