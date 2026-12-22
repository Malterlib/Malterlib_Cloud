// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Virtualization/VirtualMachine>

#include "Malterlib_Cloud_App_AppManager_EnvironmentActor.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMAgentInstaller.h"

namespace NMib::NCloud::NAppManager
{
	struct CVMEnvironmentActor : public CEnvironmentActor
	{
		CVMEnvironmentActor(CEnvironmentActorOptions &&_Options);

		TCFuture<CPreparedEnvironment> f_Prepare(CEnvironmentAgentParams _Agent) override;
		TCFuture<void> f_Launch() override;
		TCFuture<CEnvironmentAgentSetup> f_SetupAgent() override;
		TCFuture<CStr> f_GetAgentLog() override;
		TCFuture<void> f_SetAgentConnected(bool _bConnected) override;

	protected:
		void fp_AbortStart() override;
		TCFuture<void> fp_StopInstance(bool _bGuestShutsDown) override;
		TCFuture<void> fp_ForceStop() override;
		TCFuture<void> fp_Destroy() override;

	private:
		TCFuture<void> fp_CheckHost();
		bool fp_CanInstallAgent() const;
		TCFuture<void> fp_CreateConnectSettings(CEnvironmentAgentParams _Agent);
		TCFuture<TCActor<NVirtualization::CVirtualMachineActor>> fp_CreateMachine();

		CVMAgentInstaller mp_AgentInstaller;
		TCActor<NVirtualization::CVirtualMachineActor> mp_Machine;
		NVirtualization::EVirtualizationBackend mp_Backend = NVirtualization::EVirtualizationBackend_Default;
		NVirtualization::CMacOSGuestProvisioning mp_Provisioning;
		CStr mp_AgentExecutable;
		CStr mp_AgentFingerprint;
		CStr mp_LaunchID;
		CStr mp_ConnectSettings;
		CActorSubscription mp_TicketSubscription;
	};
}
