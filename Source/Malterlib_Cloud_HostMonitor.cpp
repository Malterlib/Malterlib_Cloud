// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Process/ProcessLaunchActor>

#include "Malterlib_Cloud_HostMonitor.h"
#include "Malterlib_Cloud_HostMonitor_Internal.h"

namespace NMib::NCloud
{
	CHostMonitor::CHostMonitor
		(
			TCActor<CDistributedAppSensorStoreLocal> const &_SensorStore
			, TCActor<CDistributedAppLogStoreLocal> const &_LogStore
			, TCActor<NDatabase::CDatabaseActor> const &_Database
			, TCMap<CStr, CEJsonSorted> const &_SensorMetadata
			, TCMap<CStr, CEJsonSorted> const &_LogMetadata
		)
		: mp_pInternal(fg_Construct(this, _SensorStore, _LogStore, _Database, _SensorMetadata, _LogMetadata))
	{
	}

	CHostMonitor::~CHostMonitor() = default;

	CHostMonitor::CInternal::CInternal
		(
			CHostMonitor *_pThis
			, TCActor<CDistributedAppSensorStoreLocal> const &_SensorStore
			, TCActor<CDistributedAppLogStoreLocal> const &_LogStore
			, TCActor<CDatabaseActor> const &_Database
			, TCMap<CStr, CEJsonSorted> const &_SensorMetadata
			, TCMap<CStr, CEJsonSorted> const &_LogMetadata
		)
		: m_SensorStore(_SensorStore)
		, m_LogStore(_LogStore)
		, m_Database(_Database)
		, m_SensorMetadata(_SensorMetadata)
		, m_LogMetadata(_LogMetadata)
		, m_pThis(_pThis)
	{
	}

	auto CHostMonitor::f_Init(CConfig _Config) -> TCFuture<CInitResult>
	{
		DMibFastCheck(!_Config.m_Interval.f_IsInvalid());
		DMibFastCheck(_Config.m_Interval == 0.0 || _Config.m_Interval >= mc_MinimumHostMonitorInterval);

		DMibFastCheck(!_Config.m_PatchInterval.f_IsInvalid());
		DMibFastCheck(_Config.m_PatchInterval == 0.0 || _Config.m_PatchInterval >= mc_MinimumHostMonitorPatchInterval);

		if (_Config.m_PatchInterval != 0.0 && _Config.m_PatchInterval < _Config.m_Interval)
			co_return DMibErrorInstance("Patch interval cannot be lower than interval");

		auto &Internal = *mp_pInternal;
		if (Internal.m_bInitialized)
			co_return DMibErrorInstance("Host monitor has already been initialized");

		auto AsyncDestroy = co_await fg_AsyncDestroy
			(
				[&]() -> TCFuture<void>
				{
					auto Future = Internal.f_Cleanup();
					co_await fg_Move(Future);

					co_return {};
				}
			)
		;

		Internal.m_Config = fg_Move(_Config);

		co_await Internal.f_SetupDatabase();

		Internal.m_CurrentOsVersion = co_await Internal.f_GetOsNameAndVersion();

		CInitResult Result;
		Result.m_OsName = Internal.m_CurrentOsVersion.m_Identifier;

		if (Internal.m_Config.m_Interval != 0.0 || Internal.m_Config.m_PatchInterval != 0.0)
		{
			Internal.m_UpdateTimerSubscription = co_await fg_RegisterTimer
				(
					Internal.m_Config.m_Interval ? Internal.m_Config.m_Interval : 60.0
					, [this]() -> TCFuture<void>
					{
						auto &Internal = *mp_pInternal;

						auto Result = co_await Internal.CInternal::f_PeriodicUpdate().f_Wrap();
						if (!Result)
							DMibLogWithCategory(Malterlib/Cloud/HostMonitor, Error, "Failed to run periodic update");

						co_return {};
					}
				)
			;
		}

		if (Internal.m_Config.m_PatchInterval != 0.0)
			Internal.f_PeriodicUpdate_Patch(true) > fg_LogError("Malterlib/Cloud/HostMonitor", "Failed to run initial patch update");

		Internal.m_bInitialized = true;

		AsyncDestroy.f_Clear();

		co_return fg_Move(Result);
	}

	TCFuture<void> CHostMonitor::CInternal::f_PeriodicUpdate()
	{
		auto OnResume = co_await m_pThis->f_CheckDestroyedOnResume();

		auto SequenceSubscription = co_await m_UpdatePeriodicSequencer.f_Sequence();

		co_await (f_PeriodicUpdate_Diskspace(true) + f_PeriodicUpdate_Patch(true) + f_PeriodicUpdate_Memory(true));

		co_return {};
	}

	TCUnsafeFuture<void> CHostMonitor::CInternal::CMonitoredPath::f_Destroy()
	{
		// Nothing accessed after suspend

		TCFutureVector<void> Destroys;

		if (m_FreeReporter)
		{
			fg_Move(m_FreeReporter->m_fReportReadings).f_Destroy() > Destroys;
			m_FreeReporter.f_Clear();
		}

		if (m_FreePercentReporter)
		{
			fg_Move(m_FreePercentReporter->m_fReportReadings).f_Destroy() > Destroys;
			m_FreePercentReporter.f_Clear();
		}

		if (m_TotalReporter)
		{
			fg_Move(m_TotalReporter->m_fReportReadings).f_Destroy() > Destroys;
			m_TotalReporter.f_Clear();
		}

		co_await fg_AllDone(Destroys);

		co_return {};
	}

	TCFuture<void> CHostMonitor::f_EndPatching()
	{
		mp_pInternal->f_EndPatching();

		co_return {};
	}

	// The end of the patching, as at the shutdown of its application, which has to end within 90 seconds, ends the package manager runs of the
	// patching instead of waiting for them, and refuses later ones. The next patching recovers what an ended run left.
	void CHostMonitor::CInternal::f_EndPatching()
	{
		m_bPatchingEnded = true;
		for (auto &LaunchActor : m_PackageManagerLaunches)
			fg_TempCopy(LaunchActor)(&NProcess::CProcessLaunchActor::f_TerminateProcessTree) > fg_LogWarning("Malterlib/Cloud/HostMonitor", "Failed to end a package manager run");
	}

	TCFuture<void> CHostMonitor::fp_Destroy()
	{
		co_await mp_pInternal->f_Cleanup();

		co_return {};
	}

	TCFuture<void> CHostMonitor::CInternal::f_Cleanup()
	{
		CLogError LogError("Malterlib/Cloud/HostMonitor");

		f_EndPatching();

		if (m_UpdateTimerSubscription)
			co_await fg_Exchange(m_UpdateTimerSubscription, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy update timer subscription");

		{
			TCFutureVector<void> Results;

			for (auto &Config : m_MonitoredConfigs)
			{
				for (auto &File : Config.m_Files)
					fg_Move(File.m_UpdateSequencer).f_Destroy() > Results;
			}

			fg_Move(m_UpdatePeriodicSequencer).f_Destroy() > Results;
			fg_Move(m_UpdatePeriodicDiskSpaceSequencer).f_Destroy() > Results;
			fg_Move(m_UpdatePeriodicPatch).f_Destroy() > Results;

			co_await fg_AllDone(Results).f_Wrap() > fg_LogError("Malterlib/Cloud/HostMonitor", "Failed to destroy sequencers");
		}

		TCFutureVector<void> Destroys;

		for (auto &MonitoredPath : m_MonitoredPaths)
			MonitoredPath.f_Destroy() > Destroys;

		if (m_OsVersionReporter && m_OsVersionReporter->m_fReportReadings)
			fg_Move(m_OsVersionReporter->m_fReportReadings).f_Destroy() > Destroys;

		if (m_OsVersionStatusReporter && m_OsVersionStatusReporter->m_fReportReadings)
			fg_Move(m_OsVersionStatusReporter->m_fReportReadings).f_Destroy() > Destroys;

		if (m_OsPatchStatusReporter && m_OsPatchStatusReporter->m_fReportReadings)
			fg_Move(m_OsPatchStatusReporter->m_fReportReadings).f_Destroy() > Destroys;

		for (auto &Reporter : m_MemoryReporters)
		{
			if (Reporter.m_SensorReporter && Reporter.m_SensorReporter->m_fReportReadings)
				fg_Move(Reporter.m_SensorReporter->m_fReportReadings).f_Destroy() > Destroys;
		}

		co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy host monitor");

		co_return {};
	}
}
