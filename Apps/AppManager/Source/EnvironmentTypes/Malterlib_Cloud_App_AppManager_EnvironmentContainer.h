// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "Malterlib_Cloud_App_AppManager_ContainerData.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentProcess.h"

namespace NMib::NCloud::NAppManager
{
	struct CContainerEnvironmentOptions
	{
		CContainerOptions m_Container;
		CContainerDataOptions m_Data;
		CStr m_AgentDirectory;
		CStr m_SocketDirectory;
		CStr m_LocalHost; /// The host name of the local address of the AppManager.
		CStr m_HostID;
		bool m_bImagePulled = false;
	};

	struct CContainerEnvironmentActor : public CEnvironmentActor
	{
		CContainerEnvironmentActor(CEnvironmentActorOptions &&_Options, CContainerEnvironmentOptions &&_ContainerOptions);

		TCFuture<CPreparedEnvironment> f_Prepare(CEnvironmentAgentParams _Agent) override;
		TCFuture<void> f_Launch() override;
		TCFuture<CEnvironmentAgentSetup> f_SetupAgent() override;

	protected:
		void fp_AbortStart() override;
		TCFuture<void> fp_StopInstance(bool _bGuestShutsDown) override;
		TCFuture<void> fp_ForceStop() override;
		TCFuture<void> fp_Destroy() override;

	private:
		CAppManagerContainerLaunch fp_BuildLaunch(CEnvironmentAgentParams const &_Agent) const;
		CStr fp_Fingerprint(CAppManagerContainerLaunch const &_Launch, CEnvironmentAgentParams const &_Agent) const;

		CContainerEnvironmentOptions const mp_ContainerOptions;
		TCActor<CContainerActor> const mp_Container;
		CEnvironmentAgentProcess mp_AgentProcess;
		TCVector<CStr> mp_ClientArguments;
		bool mp_bCreatesContainer = false; /// Use the longer AppleContainer connection timeout when creating a container.
		NWeb::NHTTP::CUrl mp_AgentAddress;
	};
}
