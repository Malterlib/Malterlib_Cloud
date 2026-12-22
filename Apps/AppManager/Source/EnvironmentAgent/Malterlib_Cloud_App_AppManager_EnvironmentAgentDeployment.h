// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/DistributedApp>

namespace NMib::NCloud::NAppManager
{
	struct CAgentDeploymentSettings
	{
		bool m_bEnvironmentAgent = false;
		CStr m_EnvironmentHostID;
		TCOptional<CStr> m_UserGroupNameTransform;
		CStr m_EnvironmentStateRoot;
	};

	CAgentDeploymentSettings const &fg_GetAgentDeploymentSettings();
	void fg_SetAgentAppSettings(CDistributedAppActor_Settings &o_Settings);
}
