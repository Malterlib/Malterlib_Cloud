// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentProcess.h"

namespace NMib::NCloud::NAppManager
{
	struct CLocalEnvironmentActor : public CEnvironmentActor
	{
		CLocalEnvironmentActor(CEnvironmentActorOptions &&_Options);

		TCFuture<CPreparedEnvironment> f_Prepare(CEnvironmentAgentParams _Agent) override;
		TCFuture<void> f_Launch() override;

	protected:
		TCFuture<void> fp_StopInstance(bool _bGuestShutsDown) override;
		TCFuture<void> fp_ForceStop() override;
		TCFuture<void> fp_Destroy() override;

	private:
		CStr fp_StateDirectory() const;

		CEnvironmentAgentProcess mp_AgentProcess;
		CEnvironmentAgentParams mp_Agent;
		CStr mp_LaunchID;
	};
}
