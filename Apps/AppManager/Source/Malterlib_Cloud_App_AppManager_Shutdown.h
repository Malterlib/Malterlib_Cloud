// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/DistributedAppInProcess>
#include <Mib/Time/Stopwatch>

#include "Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	struct CShutdownController : public NConcurrency::CActorInternal
	{
		CShutdownController();

		void f_BeginShutdown(fp64 _Budget);
		void f_BeginDestroy(fp64 _Budget);
		void f_EndLaunches();
		void f_EndShortCommands();
		void f_AbortWork();
		void f_EndWaits();
		NConcurrency::TCFuture<void> f_DestroyLauncher();

		bool f_IsShuttingDown() const;
		bool f_RefusesLaunches() const;

		fp64 f_GracefulTimeLeft() const;
		fp64 f_ForceStopTimeLeft() const;

		NConcurrency::CActorSubscription f_RegisterAbort(NFunction::TCFunctionMovable<void ()> &&_fAbort);
		template <typename tf_CResult>
		NConcurrency::TCFuture<tf_CResult> f_EndAtShutdown(NConcurrency::TCFuture<tf_CResult> &&_Future);

		void f_SetInProcessDestroyDeadline(NConcurrency::TCActor<NConcurrency::CDistributedAppInProcessActor> const &_Launcher) const;

		NConcurrency::TCActor<CProcessLauncherActor> const &f_Launcher() const;

	private:
		using CCallbacks = NContainer::TCMap<uint64, NFunction::TCFunctionMovable<void ()>>;

		static NException::CExceptionPointer fsp_ShuttingDownError();

		void fp_StartDeadlines(fp64 _Budget);
		fp64 fp_ForceStopDeadline() const;
		fp64 fp_TimeLeft(fp64 _Deadline) const;

		NConcurrency::TCActor<CProcessLauncherActor> mp_Launcher;
		CCallbacks mp_Aborts;           // Work that a shutdown, or a destroy without one, aborts
		CCallbacks mp_EndWaits;         // Waits that a shutdown ends
		uint64 mp_iCallback = 0;
		NTime::CStopwatch mp_Stopwatch; // Valid once a shutdown, or a destroy without one, began
		fp64 mp_Budget = 0.0;
		bool mp_bShuttingDown = false;
		bool mp_bRefusesLaunches = false;
	};
}

#include "Malterlib_Cloud_App_AppManager_Shutdown.hpp"
