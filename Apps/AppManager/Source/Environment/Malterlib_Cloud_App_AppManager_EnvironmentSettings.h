// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Cloud/AppManager>
#include <Mib/Concurrency/DistributedActorTrustManager>
#include <Mib/Encoding/EJson>

namespace NMib::NCloud::NAppManager
{
	enum EEnvironmentSetting
	{
		EEnvironmentSetting_None                = 0
		, EEnvironmentSetting_Type              = DMibBit(0)
		, EEnvironmentSetting_AgentApplication  = DMibBit(1)
		, EEnvironmentSetting_AutoStart         = DMibBit(2)
		, EEnvironmentSetting_ParentApplication = DMibBit(3)
		, EEnvironmentSetting_OSDependencies    = DMibBit(4)
	};

	struct CEnvironmentSettings
	{
		using EEnvironmentType = CAppManagerInterface::EEnvironmentType;

		bool f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error);
		void f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source);
		void f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings);
		EEnvironmentSetting f_ChangedSettings(CEnvironmentSettings const &_Other) const;
		bool f_Validate(CStr &o_Error) const;
		void f_AddPermissionQueries(NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions, EEnvironmentSetting _ChangedSettings) const;

		EEnvironmentType m_Type = CAppManagerInterface::EEnvironmentType_Local;
		CStr m_AgentApplication;
		CStr m_ParentApplication; /// Stores the environment under this application's directory, which can be encrypted.

		bool m_bAutoStart = true;

		TCVector<CStr> m_OSDependencies;
	};
}
