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
		, EEnvironmentSetting_VMImage           = DMibBit(5)
		, EEnvironmentSetting_VMBackend         = DMibBit(6)
		, EEnvironmentSetting_VMCPUCount        = DMibBit(7)
		, EEnvironmentSetting_VMMemoryMB        = DMibBit(8)
		, EEnvironmentSetting_VMDataDiskGB      = DMibBit(9)
	};

	struct CEnvironmentTraits
	{
		CStr m_GuestPlatform;
		CStr m_GuestDataRoot;
		bool m_bRunsInGuest = false; /// Runs in a VM, with deadlines for host waits.
		bool m_bHasWindow = false;
		bool m_bHasMachineBundle = false;
		bool m_bAgentShutsDownMachine = false;
	};

	struct CEnvironmentSettings
	{
		using EEnvironmentType = CAppManagerInterface::EEnvironmentType;

		bool f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error);
		void f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source);
		void f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings);
		EEnvironmentSetting f_ChangedSettings(CEnvironmentSettings const &_Other) const;
		CEnvironmentTraits f_Traits() const;
		bool f_Validate(CStr &o_Error) const;
		void f_AddPermissionQueries(NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions, EEnvironmentSetting _ChangedSettings, EEnvironmentType _Type) const;

		EEnvironmentType m_Type = CAppManagerInterface::EEnvironmentType_Local;
		CStr m_AgentApplication;
		CStr m_ParentApplication; /// Stores the environment under this application's directory, which can be encrypted.

		CStr m_VMImage;
		CStr m_VMBackend;
		uint32 m_VMCPUCount = 0;
		uint64 m_VMMemoryMB = 0;
		uint64 m_VMDataDiskGB = 0; /// Initial size of the VM data disk. Zero selects the default.

		bool m_bAutoStart = true;

		TCVector<CStr> m_OSDependencies;
	};
}
