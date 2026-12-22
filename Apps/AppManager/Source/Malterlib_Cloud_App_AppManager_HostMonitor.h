// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CHostMonitorController : public CActorInternal
	{
		CHostMonitorController(CAppManagerActor *_pThis);

		void f_ReadIntervals(CEJsonSorted const &_Params);
		TCFuture<void> f_Start(CEJsonSorted _AutoUpdateConfig);
		uint64 f_ReceiveConfig(CStr const &_AutoUpdateConfig);
		TCFuture<void> f_ConfigureFromHost(CStr _AutoUpdateConfig, uint64 _iRequest);
		TCFuture<void> f_CountRequestedEnvironmentRestart();

		TCActor<CHostMonitor> const &f_Monitor() const;
		CStr const &f_OsName() const;
		bool f_IsEnvironmentPatching() const;

		void f_EndPatching();
		TCFuture<void> f_CancelScheduledReboot();
		TCFuture<void> f_DestroyConfigureSequencer();
		TCFuture<void> f_Destroy();

	private:
		CHostMonitor::CConfig fp_MakeConfig(CEJsonSorted const &_AutoUpdateConfig);
		void fp_SetAgentConfig(CHostMonitor::CConfig &o_Config);
		TCFuture<void> fp_MonitorPaths();
		void fp_ApplyPendingConfig();

		TCFuture<void> fp_OnPatchingChanged(bool _bPatching, umint _Generation);
		TCFuture<void> fp_CheckPatchingAdmitted(umint _Generation);

		NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> fp_RebootNeededFunctor(CEJsonSorted const &_AutoUpdateConfig);
		TCFuture<void> fp_OnRebootNeeded(CHostMonitorRebootSchedule _Schedule, umint _Generation);

		CAppManagerActor *mp_pThis;

		fp64 mp_Interval = CHostMonitor::mc_DefaultHostMonitorInterval;
		fp64 mp_PatchInterval = CHostMonitor::mc_DefaultHostMonitorPatchInterval;
		fp64 mp_MemoryInterval = CHostMonitor::mc_DefaultHostMonitorMemoryInterval;

		TCActor<CHostMonitor> mp_Monitor;
		umint mp_Generation = 0; /// Generation used to discard replies from a replaced monitor.
		CStr mp_OsName;

		CSequencer mp_ConfigureSequencer{"AppManagerActor HostMonitorConfigureSequencer"}; /// Serializes agent host monitor replacements.
		CStr mp_AppliedConfig;                                                             /// Agent monitor configuration recorded before initialization.
		TCOptional<CStr> mp_PendingConfig;                                                 /// A replacement configuration waits until patching ends.
		uint64 mp_iPendingConfigRequest = 0;
		uint64 mp_iConfigRequest = 0;
		uint64 mp_iConfigRequestOfMonitor = 0;

		CActorSubscription mp_PackageManagerTurn; /// Holds the package manager for the duration of automatic patching.
		bool mp_bEnvironmentPatching = false;

		CActorSubscription mp_MainDirectoryMonitorSubscription;
		CActorSubscription mp_EnvironmentDataRootMonitorSubscription; /// Monitors the environment-managed application storage volume when present.
		CActorSubscription mp_MainConfigFileMonitorSubscription;

		CActorSubscription mp_RebootTimerSubscription;
		bool mp_bRebootScheduled = false;
	};
}
