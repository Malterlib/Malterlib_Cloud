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

		TCActor<CHostMonitor> const &f_Monitor() const;
		CStr const &f_OsName() const;

		void f_EndPatching();
		TCFuture<void> f_CancelScheduledReboot();
		TCFuture<void> f_Destroy();

	private:
		CHostMonitor::CConfig fp_MakeConfig(CEJsonSorted const &_AutoUpdateConfig);
		TCFuture<void> fp_MonitorPaths();

		TCFuture<void> fp_OnPatchingChanged(bool _bPatching);
		TCFuture<void> fp_CheckPatchingAdmitted();

		NConcurrency::TCActorFunctor<NConcurrency::TCFuture<void> ()> fp_RebootNeededFunctor(CEJsonSorted const &_AutoUpdateConfig);
		TCFuture<void> fp_OnRebootNeeded(CHostMonitorRebootSchedule _Schedule);

		CAppManagerActor *mp_pThis;

		fp64 mp_Interval = CHostMonitor::mc_DefaultHostMonitorInterval;
		fp64 mp_PatchInterval = CHostMonitor::mc_DefaultHostMonitorPatchInterval;
		fp64 mp_MemoryInterval = CHostMonitor::mc_DefaultHostMonitorMemoryInterval;

		TCActor<CHostMonitor> mp_Monitor;
		CStr mp_OsName;

		CActorSubscription mp_PackageManagerTurn; /// Holds the package manager for the duration of automatic patching.

		CActorSubscription mp_MainDirectoryMonitorSubscription;
		CActorSubscription mp_MainConfigFileMonitorSubscription;

		CActorSubscription mp_RebootTimerSubscription;
		bool mp_bRebootScheduled = false;
	};
}
