// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/LogError>
#include <Mib/CommandLine/TableRenderer>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<void> CAppManagerActor::fp_InitHostMonitor(CEJsonSorted _AutoUpdateConfig)
	{
		++mp_HostMonitorGeneration;
		mp_HostMonitor = fg_Construct(mp_SensorStore, mp_LogStore, mp_DatabaseActor, mp_LogMetadata, mp_SensorMetadata);

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("Startup aborted");
					return {};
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

		if (_AutoUpdateConfig.f_IsObject())
		{
			if (_AutoUpdateConfig.f_GetMemberValue("NormalUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates;

			if (_AutoUpdateConfig.f_GetMemberValue("SecurityUpdates", false).f_Boolean())
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates;

			if (_AutoUpdateConfig.f_GetMemberValue("AutomaticReboot", false).f_Boolean())
			{
				Config.m_AutomaticUpdateFlags |= CHostMonitor::EAutomaticUpdatesFlag::mc_AutomaticReboot;
				Config.m_fOnRebootNeeded = fp_HostMonitorRebootNeededFunctor(_AutoUpdateConfig);
			}
		}

		// Package managers hold exclusive locks. Serialize dependency installs with patching. The host must admit patches before they start so
		// it can defer reboots and stops, and it closes admission when stopping the environment. Replace the monitor only outside patch
		// installation and discard an older monitor's results after suspension.
		Config.m_fOnPatchingChanged = g_ActorFunctor / [this, Generation = mp_HostMonitorGeneration](bool _bPatching) -> TCFuture<void>
			{
				if (Generation != mp_HostMonitorGeneration)
					co_return DMibErrorInstance("The host monitor was replaced");

				if (_bPatching)
				{
					auto Sequence = co_await mp_OSDependenciesSequencer.f_Sequence();
					if (Generation != mp_HostMonitorGeneration)
					{
						co_await Sequence->f_Destroy();
						co_return DMibErrorInstance("The host monitor was replaced");
					}

					// Settings that a newer configuration from the host supersedes don't start patching, which would hold the replacement until it
					// ended. The newer configuration replaces the monitor or confirms its settings.
					if (mp_iHostMonitorConfigRequest != mp_iHostMonitorConfigRequestOfMonitor)
					{
						co_await Sequence->f_Destroy();
						co_return DMibErrorInstance("A newer host monitor configuration is pending");
					}

					// Shutdown ends the patching, so patching doesn't start once the shutdown of the distributed app began
					if (mp_State.m_bStoppingApp || mp_bStoppingApp)
					{
						co_await Sequence->f_Destroy();
						co_return DMibErrorInstance("The AppManager is shutting down");
					}

					mp_PatchingOSDependenciesSequence = fg_Move(Sequence);
				}
				else if (mp_PatchingOSDependenciesSequence)
				{
					co_await fg_Exchange(mp_PatchingOSDependenciesSequence, nullptr)->f_Destroy();
					if (Generation != mp_HostMonitorGeneration)
						co_return DMibErrorInstance("The host monitor was replaced");
				}

				if (!mp_bEnvironmentAgent)
					co_return {};

				if (_bPatching && !mp_EnvironmentHostActor)
				{
					co_await fg_Exchange(mp_PatchingOSDependenciesSequence, nullptr)->f_Destroy();
					fp_ApplyPendingHostMonitorConfig();
					co_return DMibErrorInstance("Not connected to the environment host");
				}

				mp_bEnvironmentPatching = _bPatching;
				if (!_bPatching)
					fp_ApplyPendingHostMonitorConfig();

				auto Result = co_await fp_ReportEnvironmentBusyToHost().f_Wrap();

				// A configuration that arrives while the host admits patching waits for the patching to end, so settings that it superseded meanwhile
				// don't start it either
				if (Result && _bPatching && mp_iHostMonitorConfigRequest != mp_iHostMonitorConfigRequestOfMonitor)
				{
					// An exception can only be set on an empty result
					Result.f_Clear();
					Result.f_SetException(DMibErrorInstance("A newer host monitor configuration is pending"));
				}

				if (!Result && _bPatching && Generation == mp_HostMonitorGeneration)
				{
					mp_bEnvironmentPatching = false;
					if (mp_PatchingOSDependenciesSequence)
						co_await fg_Exchange(mp_PatchingOSDependenciesSequence, nullptr)->f_Destroy();

					// A timed-out report may still have reached the host.
					fp_ReportEnvironmentBusyToHost() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to report the environment update state");
					fp_ApplyPendingHostMonitorConfig();
				}

				co_return Result;
			}
		;

		// The settings that admitted patching can be superseded while the host monitor probes dpkg, which it does after the admission, under the
		// package manager turn, and while it repairs dpkg and refreshes the indexes before an upgrade. The end of the patching applies the newer
		// configuration. A shutdown that begins meanwhile ends the patching, so no new repair or upgrade starts after it.
		Config.m_fCheckPatchingAdmitted = g_ActorFunctor / [this, Generation = mp_HostMonitorGeneration]() -> TCFuture<void>
			{
				if (Generation != mp_HostMonitorGeneration)
					co_return DMibErrorInstance("The host monitor was replaced");

				if (mp_iHostMonitorConfigRequest != mp_iHostMonitorConfigRequestOfMonitor)
					co_return DMibErrorInstance("A newer host monitor configuration is pending");

				if (mp_State.m_bStoppingApp || mp_bStoppingApp)
					co_return DMibErrorInstance("The AppManager is shutting down");

				co_return {};
			}
		;

		if (mp_bEnvironmentAgent)
		{
			// A container uses the kernel of its host or outer VM, so skip the kernel reboot check.
			Config.m_bKernelManagedExternally = mp_bEnvironmentContainer;

			// Treat missing apt-check as unknown in containers and guests configured to install patches automatically. The agent's Ubuntu
			// dependencies supply it. Local agents receive no automatic patch settings. A monitor-only guest without apt-check reports its
			// patches like a host without it.
			Config.m_bPatchCheckRequired
				= mp_bEnvironmentContainer
				|| fg_IsSet(Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates)
				|| fg_IsSet(Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates)
			;

			Config.m_fPackageManagerTurn = g_ActorFunctor / [this]() -> TCFuture<CActorSubscription>
				{
					co_return co_await mp_OSDependenciesSequencer.f_Sequence();
				}
			;

			// Containers lack a timer to refresh package indexes. The patch check needs fresh indexes even in monitor-only mode. Report pending
			// patches as unknown when the required check is unavailable or the index refresh fails. A read-only container can't refresh its
			// indexes and is patched by replacing its image, so its pending patches are unknown.
			Config.m_bRefreshPackageIndexes = mp_bEnvironmentContainer;

			// A Local agent shares the package manager of the host, whose AppManager repairs it under its own package manager turn. The root of a
			// read-only container is its image unchanged, which nothing in the container can leave with an interrupted installation, so it never
			// needs a repair.
			Config.m_bRepairPackageManager = !mp_bEnvironmentLocal;
		}

#ifndef DPlatformFamily_Linux
		if
		(
			mp_bEnvironmentAgent
			&&
			(
				fg_IsSet(Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_NormalUpdates)
				|| fg_IsSet(Config.m_AutomaticUpdateFlags, CHostMonitor::EAutomaticUpdatesFlag::mc_SecurityUpdates)
			)
		)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "The environment host configures automatic OS updates, which only Linux environments install");
		}
#endif

		auto InitResult = co_await mp_HostMonitor(&CHostMonitor::f_Init, fg_Move(Config));
		mp_OsName = InitResult.m_OsName;

		{
			CHostMonitor::CMonitorPathOptions PathOptions;

			// Monitor the root filesystem because OS updates and other writes outside application storage can fill it.
			if (mp_bEnvironmentAgent)
				PathOptions.m_Path = "/";
			else
				PathOptions.m_Path = mp_State.m_RootDirectory;

			auto MonitorResult = co_await mp_HostMonitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
			if (MonitorResult)
				mp_MainDirectoryMonitorSubscription = fg_Move(*MonitorResult);
			else
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to monitor main directory: {}", MonitorResult.f_GetExceptionStr());
		}

		// Monitor environment-managed application storage separately because it lives on its own volume.
		if (mp_bEnvironmentAgent && !mp_EnvironmentDataRoot.f_IsEmpty())
		{
			auto DataRootResult = co_await fp_EnsureEnvironmentDataRoot().f_Wrap();
			if (DataRootResult)
			{
				CHostMonitor::CMonitorPathOptions PathOptions;
				PathOptions.m_Path = mp_EnvironmentDataRoot;

				auto MonitorResult = co_await mp_HostMonitor(&CHostMonitor::f_MonitorPath, PathOptions).f_Wrap();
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

	TCFuture<void> CAppManagerActor::fp_ConfigureHostMonitorFromHost(CStr _AutoUpdateConfig, uint64 _iRequest)
	{
		auto SequenceSubscription = co_await mp_HostMonitorConfigureSequencer.f_Sequence();

		// A configuration that waited for patching to end can get its turn after a newer one, which then applies
		if (_iRequest != mp_iHostMonitorConfigRequest)
			co_return {};

		if (mp_HostMonitor && _AutoUpdateConfig == mp_AppliedHostMonitorConfig)
		{
			mp_iHostMonitorConfigRequestOfMonitor = _iRequest;
			mp_PendingHostMonitorConfig.f_Clear();
			co_return {};
		}

		// Destroying the monitor interrupts the package manager and can leave packages broken. Defer replacement until patching ends.
		if (mp_HostMonitor && (mp_bEnvironmentPatching || mp_PatchingOSDependenciesSequence))
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting the host monitor with a changed configuration from the environment host once its patching ends");
			mp_PendingHostMonitorConfig = fg_Move(_AutoUpdateConfig);
			mp_iPendingHostMonitorConfigRequest = _iRequest;
			co_return {};
		}

		mp_PendingHostMonitorConfig.f_Clear();

		CEJsonSorted Config;
		if (!_AutoUpdateConfig.f_IsEmpty())
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the host monitor configuration from the environment host");

			Config = CEJsonSorted::fs_FromString(_AutoUpdateConfig);
		}

		// Host monitor configuration is fixed at initialization.
		if (mp_HostMonitor)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting the host monitor with a changed configuration from the environment host");

			// A replaced monitor must discard any results from in-flight calls.
			++mp_HostMonitorGeneration;

			mp_MainDirectoryMonitorSubscription = {};
			mp_EnvironmentDataRootMonitorSubscription = {};
			mp_MainConfigFileMonitorSubscription = {};

			// The old restart timer reflects settings that no longer apply. A container restart that only the old monitor still needs is dropped:
			// configuration changes are rare, and the next upgrade that changes files requests it again.
			if (mp_RebootScheduleTimerSubscrption)
			{
				co_await fg_Exchange(mp_RebootScheduleTimerSubscrption, nullptr)->f_Destroy().f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to cancel the scheduled environment restart")
				;
			}
			mp_bRebootScheduled = false;

			co_await fg_Move(mp_HostMonitor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the host monitor");

			// A newer configuration that came during the teardown starts the replacement with its own settings once this returns
			if (_iRequest != mp_iHostMonitorConfigRequest)
				co_return {};
		}

		// The monitor can patch during its initialization, so its settings are recorded with its request before it starts. A configuration
		// received meanwhile is compared with them and gets a new request unless it equals them.
		mp_iHostMonitorConfigRequestOfMonitor = _iRequest;
		mp_AppliedHostMonitorConfig = _AutoUpdateConfig;
		auto InitResult = co_await fp_InitHostMonitor(fg_Move(Config)).f_Wrap();
		if (!InitResult)
		{
			// A configuration that failed initialization remains eligible for retry.
			if (mp_HostMonitor)
				co_await fg_Move(mp_HostMonitor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the host monitor");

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

	void CAppManagerActor::fp_ApplyPendingHostMonitorConfig()
	{
		if (!mp_PendingHostMonitorConfig)
			return;

		CStr Config = fg_Move(*mp_PendingHostMonitorConfig);
		mp_PendingHostMonitorConfig.f_Clear();

		fp_ConfigureHostMonitorFromHost(fg_Move(Config), mp_iPendingHostMonitorConfigRequest)
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to configure the host monitor from the environment host")
		;
	}

	void CAppManagerActor::fp_BuildCommandLine_HostMonitor(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		auto HostMonitor = o_CommandLine.f_AddSection("Host Monitor", "Commands to manage host monitor.");

		HostMonitor.f_RegisterCommand
			(
				{
					"Names"_o= _o["--host-monitor-config-list"]
					, "Description"_o= "List monitored config files."
					, "Options"_o=
					{
						CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_HostMonitorConfigList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		HostMonitor.f_RegisterCommand
			(
				{
					"Names"_o= _o["--host-monitor-config-version-list"]
					, "Description"_o= "List monitored config files."
					, "Parameters"_o=
					{
						"FileName?"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The name of the config file to list versions for. If not specified all files are displayed."
						}
					}
					, "Options"_o=
					{
						"Verbose?"_o=
						{
							"Names"_o= _o["--verbose", "-v"]
							, "Default"_o= false
							, "Description"_o= "Display more extensive information about the config file versions."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_HostMonitorConfigVersionList(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		HostMonitor.f_RegisterCommand
			(
				{
					"Names"_o= _o["--host-monitor-config-contents-get"]
					, "Description"_o= "List monitored config files."
					, "Parameters"_o=
					{
						"FileName"_o=
						{
							"Type"_o= ""
							, "Description"_o= "The name of the config file to get contents for."
						}
					}
					, "Options"_o=
					{
						"Sequence?"_o=
						{
							"Names"_o= _o["--sequence", "-s"]
							, "Type"_o= 0
							, "Description"_o= "The sequence of the config file to get contents for. If not specified latest version is retrieved."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_HostMonitorConfigContentsGet(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_HostMonitorConfigList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		if (!mp_HostMonitor)
			co_return DMibErrorInstance("Host monitor not yet initialized");

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (!mp_HostMonitor)
						return DMibErrorInstance("Host monitor destroyed");
					return {};
				}
			)
		;

		auto AnsiEncoding = _pCommandLine->f_AnsiEncoding();
		CTableRenderHelper TableRenderer = _pCommandLine->f_TableRenderer();
		CTableRenderHelper::CColumnHelper Columns(0);
		Columns.f_AddHeading("File name", 0);

		TableRenderer.f_AddHeadings(&Columns);

		auto ConfigFiles = co_await mp_HostMonitor(&CHostMonitor::f_EnumConfigFiles);

		for (auto &FileName : ConfigFiles)
			TableRenderer.f_AddRow(FileName);

		TableRenderer.f_Output(_Params);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_HostMonitorConfigVersionList(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		if (!mp_HostMonitor)
			co_return DMibErrorInstance("Host monitor not yet initialized");

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (!mp_HostMonitor)
						return DMibErrorInstance("Host monitor destroyed");
					return {};
				}
			)
		;

		auto AnsiEncoding = _pCommandLine->f_AnsiEncoding();
		CTableRenderHelper TableRenderer = _pCommandLine->f_TableRenderer();
		CTableRenderHelper::CColumnHelper Columns(_Params["Verbose"].f_Boolean() ? 1 : 0);
		Columns.f_AddHeading("File Name", 0);
		Columns.f_AddHeading("Sequence", 0);
		Columns.f_AddHeading("Timestamp", 0);
		Columns.f_AddHeading("Config Type", 0);
		Columns.f_AddHeading("Exists", 0);
		Columns.f_AddHeading("Parse Error", 0);
		Columns.f_AddHeading("Digest", 1);
		Columns.f_AddHeading("Owner", 1);
		Columns.f_AddHeading("Group", 1);
		Columns.f_AddHeading("Size", 1);
		Columns.f_AddHeading("Attributes", 1);

		TableRenderer.f_AddHeadings(&Columns);

		TCSet<CStr> ConfigFiles;
		if (auto *pValue = _Params.f_GetMember("FileName"))
		{
			Columns.f_SetVerbose("File Name");
			ConfigFiles[pValue->f_String()];
		}
		else
			ConfigFiles = co_await mp_HostMonitor(&CHostMonitor::f_EnumConfigFiles);

		bool bAnyNoExists = false;
		bool bHasParseError = false;
		for (auto &FileName : ConfigFiles)
		{
			auto Versions = co_await mp_HostMonitor(&CHostMonitor::f_EnumConfigFileVersions, FileName);
			for (auto &Version : Versions)
			{
				auto &VersionKey = Versions.fs_GetKey(Version);

				if (Version.m_UniqueProperties.m_bExists)
					bAnyNoExists = true;

				if (Version.m_UniqueProperties.m_ParseError)
					bHasParseError = true;

				TableRenderer.f_AddRow
					(
						VersionKey.m_FileName
						, VersionKey.m_Sequence
						, "{tc6}"_f << Version.m_Timestamp
						, CDistributedAppInterfaceServer::fs_MonitorConfigTypeToString(Version.m_UniqueProperties.m_ConfigType)
						, Version.m_UniqueProperties.m_bExists
						, Version.m_UniqueProperties.m_Digest
						, Version.m_UniqueProperties.m_ParseError
						, Version.m_UniqueProperties.m_Owner
						, Version.m_UniqueProperties.m_Group
						, "{ns }"_f << Version.m_UniqueProperties.m_Size
						, CStr::fs_Join(CFile::fs_AttribToJson(Version.m_UniqueProperties.m_Attributes).f_StringArray(), ", ")
					)
				;
			}
		}

		if (!bHasParseError)
			Columns.f_SetVerbose("Parse Error");

		if (!bAnyNoExists)
			Columns.f_SetVerbose("Exists");

		TableRenderer.f_Output(_Params);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_HostMonitorConfigContentsGet(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		NHostMonitor::CConfigFileVersionKey Key;
		Key.m_FileName = _Params["FileName"].f_String();
		if (auto *pValue = _Params.f_GetMember("Sequence"))
			Key.m_Sequence = pValue->f_Integer();
		else
			Key.m_Sequence = TCLimitsInt<uint64>::mc_Max;

		auto Contents = co_await mp_HostMonitor(&CHostMonitor::f_GetConfigFileContents, Key);

		co_await _pCommandLine->f_StdOutBinary(Contents.m_Raw);

		co_return 0;
	}
}
