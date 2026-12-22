// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>

namespace NMib::NCloud::NAppManager
{
	struct CProcessLauncherActor : public NConcurrency::CActor
	{
		using CLaunch = NProcess::CProcessLaunchActor::CSimpleLaunch;
		using CLaunchResult = NProcess::CProcessLaunchActor::CSimpleLaunchResult;

		NConcurrency::TCFuture<CLaunchResult> f_LaunchEndedAtShutdown(CLaunch _Launch);
		NConcurrency::TCFuture<CLaunchResult> f_LaunchCancelable(CLaunch _Launch, NStr::CStr _CancelID);
		NConcurrency::TCFuture<void> f_CancelLaunch(NStr::CStr _CancelID);

		NConcurrency::TCFuture<void> f_EndLaunches();

	protected:
		NConcurrency::TCFuture<void> fp_Destroy() override;

	private:
		using CLaunchActors = NContainer::TCMap<uint64, NConcurrency::TCActor<NProcess::CProcessLaunchActor>>;

		static NConcurrency::TCFuture<void> fsp_DestroyLaunch(NConcurrency::TCActor<NProcess::CProcessLaunchActor> _LaunchActor);
		static void fsp_TerminateProcessTrees(CLaunchActors const &_LaunchActors);

		NConcurrency::TCFuture<CLaunchResult> fp_LaunchEndedAtShutdown(CLaunch _Launch, uint64 _iLaunch);

		CLaunchActors mp_LaunchesEndedAtShutdown;
		NContainer::TCMap<NStr::CStr, uint64> mp_CancelableLaunches; // In mp_LaunchesEndedAtShutdown, by cancel ID
		uint64 mp_iLaunch = 0;
		bool mp_bLaunchesEnded = false;
	};
}
