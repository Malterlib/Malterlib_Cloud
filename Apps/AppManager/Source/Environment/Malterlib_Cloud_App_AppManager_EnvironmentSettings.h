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
		EEnvironmentSetting_None                      = 0
		, EEnvironmentSetting_Type                    = DMibBit(0)
		, EEnvironmentSetting_AgentApplication        = DMibBit(1)
		, EEnvironmentSetting_AutoStart               = DMibBit(2)
		, EEnvironmentSetting_ParentApplication       = DMibBit(3)
		, EEnvironmentSetting_OSDependencies          = DMibBit(4)
		, EEnvironmentSetting_VMImage                 = DMibBit(5)
		, EEnvironmentSetting_VMBackend               = DMibBit(6)
		, EEnvironmentSetting_VMCPUCount              = DMibBit(7)
		, EEnvironmentSetting_VMMemoryMB              = DMibBit(8)
		, EEnvironmentSetting_VMDataDiskGB            = DMibBit(9)
		, EEnvironmentSetting_ContainerRuntime        = DMibBit(10)
		, EEnvironmentSetting_ContainerImage          = DMibBit(11)
		, EEnvironmentSetting_ContainerNetwork        = DMibBit(12)
		, EEnvironmentSetting_ContainerExtraMounts    = DMibBit(13)
		, EEnvironmentSetting_ContainerExtraArguments = DMibBit(14)
		, EEnvironmentSetting_MemoryLimit             = DMibBit(15)
		, EEnvironmentSetting_CPULimit                = DMibBit(16)
		, EEnvironmentSetting_ContainerReadOnly       = DMibBit(17)
	};

	struct CEnvironmentTraits
	{
		CStr m_GuestPlatform;
		CStr m_GuestDataRoot;
		bool m_bRunsInGuest = false;        /// Runs in a container or VM, with deadlines for host waits.
		bool m_bReportsMounts = false;      /// Records the host paths that the running environment keeps busy.
		bool m_bHasImagePull = false;
		bool m_bHasShell = false;
		bool m_bHasWindow = false;
		bool m_bHasContainer = false;       /// Runs in a container of a container runtime, which can outlive the AppManager.
		bool m_bHasMachineBundle = false;
		bool m_bReadOnlyRoot = false;       /// Can't install packages.
		bool m_bAgentPatchesOS = false;
		bool m_bAgentKeepsLaunchID = false; /// The agent registers with the launch ID of its installation instead of one per launch or container.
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

		EEnvironmentType m_Type = CAppManagerInterface::EEnvironmentType_Container;
		CStr m_AgentApplication;
		CStr m_ParentApplication; /// Stores the environment under this application's directory, which can be encrypted.

		CStr m_ContainerRuntime;
		CStr m_ContainerImage;
		CStr m_ContainerNetwork;
		TCMap<CStr, CStr> m_ContainerExtraMounts;
		TCVector<CStr> m_ContainerExtraArguments;

		uint64 m_MemoryLimitMB = 0;
		fp64 m_CPULimit = 0.0;
		bool m_bContainerReadOnly = false; /// A read-only root still has a writable /tmp tmpfs.

		CStr m_VMImage;
		CStr m_VMBackend;
		uint32 m_VMCPUCount = 0;
		uint64 m_VMMemoryMB = 0;
		uint64 m_VMDataDiskGB = 0; /// Initial size of the VM data disk or Colima storage image. Zero selects the default.

		bool m_bAutoStart = true;

		TCVector<CStr> m_OSDependencies;
	};
}
