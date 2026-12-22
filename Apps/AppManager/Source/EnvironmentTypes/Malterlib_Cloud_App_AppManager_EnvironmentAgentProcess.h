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
			CStr m_RequestTicketMagic;
		};

		CEnvironmentAgentProcess(CEnvironmentActorOptions const &_Options);

		TCFuture<void> f_Launch(CLaunch _Launch, NWeb::NHTTP::CUrl _AgentAddress);
		TCFuture<void> f_WaitForExit(fp64 _Timeout);
		TCFuture<void> f_Stop();
		TCFuture<void> f_TerminateProcessTree();
		TCFuture<void> f_Destroy();

		bool f_IsLaunched() const;

	private:
		void fp_OnErrorOutput(CStr const &_Output);
		void fp_OnStateChange(CProcessLaunchStateChangeVariant const &_State);

		CEnvironmentActorOptions const &mp_Options;
		TCActor<CDistributedAppInterfaceLaunchActor> mp_Launch;
		CActorSubscription mp_LaunchSubscription;
		TCVector<TCPromise<void>> mp_OnFinished;
		CStr mp_ErrorOutput;       /// The end of what the process wrote to standard error.
		bool mp_bFinished = false; /// The process launched on the host exited or failed to start.
	};
}
