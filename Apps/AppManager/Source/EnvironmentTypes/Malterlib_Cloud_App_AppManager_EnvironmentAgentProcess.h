// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Concurrency/DistributedAppInterfaceLaunch>

#include "Malterlib_Cloud_App_AppManager_EnvironmentActor.h"

namespace NMib::NCloud::NAppManager
{
	struct CEnvironmentAgentProcess : public CActorInternal
	{
		struct CLaunch
		{
			CProcessLaunchParams m_Params;
			CStr m_LaunchID;
		};

		CEnvironmentAgentProcess(CEnvironmentActorOptions const &_Options);

		TCFuture<void> f_Launch(CLaunch _Launch, NWeb::NHTTP::CUrl _AgentAddress);
		TCFuture<void> f_Stop();
		TCFuture<void> f_TerminateProcessTree();
		TCFuture<void> f_Destroy();

	private:
		void fp_OnStateChange(CProcessLaunchStateChangeVariant const &_State);

		CEnvironmentActorOptions const &mp_Options;
		TCActor<CDistributedAppInterfaceLaunchActor> mp_Launch;
		CActorSubscription mp_LaunchSubscription;
		bool mp_bFinished = false; /// The process launched on the host exited or failed to start.
	};
}
