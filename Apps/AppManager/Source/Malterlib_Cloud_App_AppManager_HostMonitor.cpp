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

	bool CAppManagerActor::CHostMonitorController::f_IsEnvironmentPatching() const
	{
		return mp_bEnvironmentPatching;
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_Start(CEJsonSorted _AutoUpdateConfig)
	{
		++mp_Generation;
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

		Config.m_fOnPatchingChanged = g_ActorFunctor / [this, Generation = mp_Generation](bool _bPatching) -> TCFuture<void>
			{
				co_return co_await fp_OnPatchingChanged(_bPatching, Generation);
			}
		;

		Config.m_fCheckPatchingAdmitted = g_ActorFunctor / [this, Generation = mp_Generation]() -> TCFuture<void>
			{
				co_return co_await fp_CheckPatchingAdmitted(Generation);
			}
		;

		if (mp_pThis->mp_pEnvironmentAgent)
			fp_SetAgentConfig(Config);

		return Config;
	}

	void CAppManagerActor::CHostMonitorController::fp_SetAgentConfig(CHostMonitor::CConfig &o_Config)
	{
		// Use the library-only restart check in a container because its kernel belongs to the host or runtime VM.
		o_Config.m_bKernelManagedExternally = mp_pThis->mp_pEnvironmentAgent->f_IsContainer();

		// Treat a missing apt-check as unknown in containers and guests configured to install patches automatically.
		o_Config.m_bPatchCheckRequired
			= mp_pThis->mp_pEnvironmentAgent->f_IsContainer()
			|| fg_IsSet(o_Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates)
			|| fg_IsSet(o_Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates)
		;

		o_Config.m_fPackageManagerTurn = g_ActorFunctor / [this]() -> TCFuture<CActorSubscription>
			{
				co_return co_await mp_pThis->mp_OSDependencyInstaller(&COSDependencyInstallerActor::f_TakePackageManagerTurn);
			}
		;

		o_Config.m_bRefreshPackageIndexes = mp_pThis->mp_pEnvironmentAgent->f_IsContainer();

		// Disable dpkg recovery for Local agents because the host maintains their shared package manager.
		o_Config.m_bRepairPackageManager = !mp_pThis->mp_pEnvironmentAgent->f_IsLocal();

#ifndef DPlatformFamily_Linux
		if
		(
			fg_IsSet(o_Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates)
			|| fg_IsSet(o_Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates)
		)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "The host requested automatic OS updates, which this guest cannot install");
		}
#endif
	}

	// Share a package manager turn with dependency installation. Ask the host to admit guest patching so it can account for the work during
	// reboot and stop. Recheck the generation after waiting for the package manager turn.
	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_OnPatchingChanged(bool _bPatching, umint _Generation)
	{
		if (_Generation != mp_Generation)
			co_return DMibErrorInstance("The host monitor was replaced");

		if (_bPatching)
		{
			auto Sequence = co_await mp_pThis->mp_OSDependencyInstaller(&COSDependencyInstallerActor::f_TakePackageManagerTurn);
			if (_Generation != mp_Generation)
			{
				co_await Sequence->f_Destroy();
				co_return DMibErrorInstance("The host monitor was replaced");
			}

			// Recheck the configuration after acquiring the package manager turn so a superseded monitor cannot start a patch pass.
			if (mp_iConfigRequest != mp_iConfigRequestOfMonitor)
			{
				co_await Sequence->f_Destroy();
				co_return DMibErrorInstance("A newer host monitor configuration is pending");
			}

			if (mp_pThis->mp_State.m_bStoppingApp)
			{
				co_await Sequence->f_Destroy();
				co_return DMibErrorInstance("The AppManager is shutting down");
			}

			mp_PackageManagerTurn = fg_Move(Sequence);
		}
		else if (mp_PackageManagerTurn)
		{
			co_await fg_Exchange(mp_PackageManagerTurn, nullptr)->f_Destroy();
			if (_Generation != mp_Generation)
				co_return DMibErrorInstance("The host monitor was replaced");
		}

		if (!mp_pThis->mp_pEnvironmentAgent)
			co_return {};

		if (_bPatching && !mp_pThis->mp_pEnvironmentAgent->f_IsHostConnected())
		{
			co_await fg_Exchange(mp_PackageManagerTurn, nullptr)->f_Destroy();
			fp_ApplyPendingConfig();
			co_return DMibErrorInstance("Not connected to the environment host");
		}

		mp_bEnvironmentPatching = _bPatching;
		if (!_bPatching)
			fp_ApplyPendingConfig();

		auto Result = co_await mp_pThis->mp_pEnvironmentAgent->f_ReportBusy().f_Wrap();

		// Recheck the monitor request after the host's admission reply. A newer configuration may be waiting for this pass to release the
		// package manager.
		if (Result && _bPatching && mp_iConfigRequest != mp_iConfigRequestOfMonitor)
		{
			Result.f_Clear();
			Result.f_SetException(DMibErrorInstance("A newer host monitor configuration is pending"));
		}

		if (!Result && _bPatching && _Generation == mp_Generation)
		{
			mp_bEnvironmentPatching = false;
			if (mp_PackageManagerTurn)
				co_await fg_Exchange(mp_PackageManagerTurn, nullptr)->f_Destroy();

			// Report completion after failed admission because a timed-out start report may still have reached the host.
			mp_pThis->mp_pEnvironmentAgent->f_ReportBusy() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report the environment update state");
			fp_ApplyPendingConfig();
		}

		co_return Result;
	}

	// Recheck admission after the package manager calls because the configuration can change while they run.
	TCFuture<void> CAppManagerActor::CHostMonitorController::fp_CheckPatchingAdmitted(umint _Generation)
	{
		if (_Generation != mp_Generation)
			co_return DMibErrorInstance("The host monitor was replaced");

		if (mp_iConfigRequest != mp_iConfigRequestOfMonitor)
			co_return DMibErrorInstance("A newer host monitor configuration is pending");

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

			if (mp_pThis->mp_pEnvironmentAgent)
				PathOptions.m_Path = "/";
			else
				PathOptions.m_Path = mp_pThis->mp_State.m_RootDirectory;

			auto MonitorResult = co_await mp_Monitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
			if (MonitorResult)
				mp_MainDirectoryMonitorSubscription = fg_Move(*MonitorResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor main directory: {}", MonitorResult.f_GetExceptionStr());
		}

		if (mp_pThis->mp_pEnvironmentAgent && !mp_pThis->mp_pEnvironmentAgent->f_DataRoot().f_IsEmpty())
		{
			auto DataRootResult = co_await mp_pThis->mp_pEnvironmentAgent->f_EnsureDataRoot().f_Wrap();
			if (DataRootResult)
			{
				CHostMonitor::CMonitorPathOptions PathOptions;
				PathOptions.m_Path = mp_pThis->mp_pEnvironmentAgent->f_DataRoot();

				auto MonitorResult = co_await mp_Monitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
				if (MonitorResult)
					mp_EnvironmentDataRootMonitorSubscription = fg_Move(*MonitorResult);
				else
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor the environment data root: {}", MonitorResult.f_GetExceptionStr());
			}
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to prepare the environment data root for monitoring: {}", DataRootResult.f_GetExceptionStr());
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

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_ConfigureFromHost(CStr _AutoUpdateConfig, uint64 _iRequest)
	{
		auto SequenceSubscription = co_await mp_ConfigureSequencer.f_Sequence();

		if (_iRequest != mp_iConfigRequest)
			co_return {};

		if (mp_Monitor && _AutoUpdateConfig == mp_AppliedConfig)
		{
			mp_iConfigRequestOfMonitor = _iRequest;
			mp_PendingConfig.f_Clear();
			co_return {};
		}

		// Defer monitor replacement while patching holds the package manager so reconfiguration cannot interrupt the install.
		if (mp_Monitor && (mp_bEnvironmentPatching || mp_PackageManagerTurn))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Host monitor will apply the new configuration after patching finishes");
			mp_PendingConfig = fg_Move(_AutoUpdateConfig);
			mp_iPendingConfigRequest = _iRequest;
			co_return {};
		}

		mp_PendingConfig.f_Clear();

		CEJsonSorted Config;
		if (!_AutoUpdateConfig.f_IsEmpty())
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the host monitor configuration from the environment host");

			Config = CEJsonSorted::fs_FromString(_AutoUpdateConfig);
		}

		if (mp_Monitor)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting the host monitor to apply the environment host's configuration");

			// Advance the generation before teardown so pending replies from the old monitor cannot update the replacement.
			++mp_Generation;

			mp_MainDirectoryMonitorSubscription = {};
			mp_EnvironmentDataRootMonitorSubscription = {};
			mp_MainConfigFileMonitorSubscription = {};

			// Cancel the old timer. A pending container restart known only to this monitor is dropped when it is replaced.
			co_await f_CancelScheduledReboot();
			mp_bRebootScheduled = false;

			co_await fg_Move(mp_Monitor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the host monitor");

			if (_iRequest != mp_iConfigRequest)
				co_return {};
		}

		// Record the request and settings before starting the monitor. Initialization can patch and must check admission against the
		// correct request.
		mp_iConfigRequestOfMonitor = _iRequest;
		mp_AppliedConfig = _AutoUpdateConfig;
		auto InitResult = co_await f_Start(fg_Move(Config)).f_Wrap();
		if (!InitResult)
		{
			if (mp_Monitor)
				co_await fg_Move(mp_Monitor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the host monitor");

			co_return InitResult.f_GetException();
		}

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Configured the host monitor from the environment host{}"
				, _AutoUpdateConfig.f_IsEmpty() ? "" : " with automatic update settings"
			)
		;

		co_return {};
	}

	void CAppManagerActor::CHostMonitorController::fp_ApplyPendingConfig()
	{
		if (!mp_PendingConfig)
			return;

		CStr Config = fg_Move(*mp_PendingConfig);
		mp_PendingConfig.f_Clear();

		f_ConfigureFromHost(fg_Move(Config), mp_iPendingConfigRequest) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to configure the host monitor from the environment host");
	}

	// Number configurations on arrival. Reuse the current number for unchanged settings when no replacement is pending so they cannot
	// interrupt admitted patching.
	uint64 CAppManagerActor::CHostMonitorController::f_ReceiveConfig(CStr const &_AutoUpdateConfig)
	{
		if (mp_Monitor && mp_iConfigRequest == mp_iConfigRequestOfMonitor && _AutoUpdateConfig == mp_AppliedConfig)
			return mp_iConfigRequest;

		return ++mp_iConfigRequest;
	}

	void CAppManagerActor::CHostMonitorController::f_EndPatching()
	{
		if (mp_Monitor)
			mp_Monitor(&CHostMonitor::f_EndPatching) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop host patching");
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_DestroyConfigureSequencer()
	{
		co_await fg_Move(mp_ConfigureSequencer).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy host monitor configure sequencer");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CHostMonitorController::f_Destroy()
	{
		if (mp_MainDirectoryMonitorSubscription)
		{
			co_await fg_Exchange(mp_MainDirectoryMonitorSubscription, nullptr)->f_Destroy().f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop monitoring the main disk volume")
			;
		}

		if (mp_EnvironmentDataRootMonitorSubscription)
		{
			co_await fg_Exchange(mp_EnvironmentDataRootMonitorSubscription, nullptr)->f_Destroy().f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to stop monitoring the environment data volume")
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
