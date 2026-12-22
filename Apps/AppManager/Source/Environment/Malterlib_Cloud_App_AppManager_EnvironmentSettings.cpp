// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_ContainerRuntime.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		// Resolves the path as the container runtimes do, which ignore repeated slashes everywhere.
		CStr fg_NormalizeGuestPath(CStr const &_Path)
		{
			TCVector<CStr> Components;
			for (auto &Component : _Path.f_Split("/"))
			{
				if (Component.f_IsEmpty() || Component == ".")
					continue;

				if (Component != "..")
					Components.f_Insert(Component);
				else if (!Components.f_IsEmpty())
					Components.f_PopBack();
			}

			return "/" + CStr::fs_Join(Components, "/");
		}
	}

	bool CEnvironmentSettings::f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error)
	{
		if (auto *pValue = _Params.f_GetMember("Type"))
		{
			auto Type = CAppManagerInterface::fs_EnvironmentTypeFromStr(pValue->f_String());
			if (!Type)
			{
				o_Error = fg_Format("'{}' is not a valid environment type. Valid types are: Local, Container, VM", pValue->f_String());
				return false;
			}

			o_ChangedSettings |= EEnvironmentSetting_Type;
			m_Type = *Type;
		}

		if (auto *pValue = _Params.f_GetMember("AgentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
			m_AgentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ParentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
			m_ParentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("AutoStart"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
			m_bAutoStart = pValue->f_Boolean();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerRuntime"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
			m_ContainerRuntime = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerImage"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerImage;
			m_ContainerImage = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerNetwork"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
			m_ContainerNetwork = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerExtraMounts"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
			m_ContainerExtraMounts.f_Clear();
			for (auto &Mount : pValue->f_Object())
				m_ContainerExtraMounts[Mount.f_Name()] = Mount.f_Value().f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerExtraArguments"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
			m_ContainerExtraArguments.f_Clear();
			for (auto &Argument : pValue->f_Array())
				m_ContainerExtraArguments.f_Insert(Argument.f_String());
		}

		if (auto *pValue = _Params.f_GetMember("ContainerReadOnly"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
			m_bContainerReadOnly = pValue->f_Boolean();
		}

		if (auto *pValue = _Params.f_GetMember("OSDependencies"))
		{
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
			m_OSDependencies.f_Clear();
			for (auto &Package : pValue->f_Array())
				m_OSDependencies.f_Insert(Package.f_String());
		}

		if (auto *pValue = _Params.f_GetMember("MemoryLimitMB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_MemoryLimit;
			if (pValue->f_AsInteger() < 0)
			{
				o_Error = "The memory limit cannot be negative";
				return false;
			}

			m_MemoryLimitMB = (uint64)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("CPULimit"))
		{
			o_ChangedSettings |= EEnvironmentSetting_CPULimit;
			m_CPULimit = pValue->f_AsFloat();
		}

		if (auto *pValue = _Params.f_GetMember("VMImage"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMImage;
			m_VMImage = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("VMBackend"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMBackend;
			m_VMBackend = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("VMCPUCount"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMCPUCount;
			m_VMCPUCount = (uint32)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("VMMemoryMB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
			m_VMMemoryMB = (uint64)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("VMDataDiskGB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;
			m_VMDataDiskGB = (uint64)pValue->f_AsInteger();
		}

		return true;
	}

	void CEnvironmentSettings::f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source)
	{
		if (_ChangedSettings & EEnvironmentSetting_Type)
			m_Type = _Source.m_Type;
		if (_ChangedSettings & EEnvironmentSetting_AgentApplication)
			m_AgentApplication = _Source.m_AgentApplication;
		if (_ChangedSettings & EEnvironmentSetting_ParentApplication)
			m_ParentApplication = _Source.m_ParentApplication;
		if (_ChangedSettings & EEnvironmentSetting_AutoStart)
			m_bAutoStart = _Source.m_bAutoStart;
		if (_ChangedSettings & EEnvironmentSetting_ContainerRuntime)
			m_ContainerRuntime = _Source.m_ContainerRuntime;
		if (_ChangedSettings & EEnvironmentSetting_ContainerImage)
			m_ContainerImage = _Source.m_ContainerImage;
		if (_ChangedSettings & EEnvironmentSetting_ContainerNetwork)
			m_ContainerNetwork = _Source.m_ContainerNetwork;
		if (_ChangedSettings & EEnvironmentSetting_ContainerExtraMounts)
			m_ContainerExtraMounts = _Source.m_ContainerExtraMounts;
		if (_ChangedSettings & EEnvironmentSetting_ContainerExtraArguments)
			m_ContainerExtraArguments = _Source.m_ContainerExtraArguments;
		if (_ChangedSettings & EEnvironmentSetting_ContainerReadOnly)
			m_bContainerReadOnly = _Source.m_bContainerReadOnly;
		if (_ChangedSettings & EEnvironmentSetting_OSDependencies)
			m_OSDependencies = _Source.m_OSDependencies;
		if (_ChangedSettings & EEnvironmentSetting_MemoryLimit)
			m_MemoryLimitMB = _Source.m_MemoryLimitMB;
		if (_ChangedSettings & EEnvironmentSetting_CPULimit)
			m_CPULimit = _Source.m_CPULimit;
		if (_ChangedSettings & EEnvironmentSetting_VMImage)
			m_VMImage = _Source.m_VMImage;
		if (_ChangedSettings & EEnvironmentSetting_VMBackend)
			m_VMBackend = _Source.m_VMBackend;
		if (_ChangedSettings & EEnvironmentSetting_VMCPUCount)
			m_VMCPUCount = _Source.m_VMCPUCount;
		if (_ChangedSettings & EEnvironmentSetting_VMMemoryMB)
			m_VMMemoryMB = _Source.m_VMMemoryMB;
		if (_ChangedSettings & EEnvironmentSetting_VMDataDiskGB)
			m_VMDataDiskGB = _Source.m_VMDataDiskGB;
	}

	void CEnvironmentSettings::f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings)
	{
		if (_Settings.m_Type)
		{
			m_Type = *_Settings.m_Type;
			o_ChangedSettings |= EEnvironmentSetting_Type;
		}
		if (_Settings.m_AgentApplication)
		{
			m_AgentApplication = *_Settings.m_AgentApplication;
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
		}
		if (_Settings.m_ParentApplication)
		{
			m_ParentApplication = *_Settings.m_ParentApplication;
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
		}
		if (_Settings.m_AutoStart)
		{
			m_bAutoStart = *_Settings.m_AutoStart;
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
		}
		if (_Settings.m_ContainerRuntime)
		{
			m_ContainerRuntime = *_Settings.m_ContainerRuntime;
			o_ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
		}
		if (_Settings.m_ContainerImage)
		{
			m_ContainerImage = *_Settings.m_ContainerImage;
			o_ChangedSettings |= EEnvironmentSetting_ContainerImage;
		}
		if (_Settings.m_ContainerNetwork)
		{
			m_ContainerNetwork = *_Settings.m_ContainerNetwork;
			o_ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
		}
		if (_Settings.m_ContainerExtraMounts)
		{
			m_ContainerExtraMounts = *_Settings.m_ContainerExtraMounts;
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
		}
		if (_Settings.m_ContainerExtraArguments)
		{
			m_ContainerExtraArguments = *_Settings.m_ContainerExtraArguments;
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
		}
		if (_Settings.m_ContainerReadOnly)
		{
			m_bContainerReadOnly = *_Settings.m_ContainerReadOnly;
			o_ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
		}
		if (_Settings.m_OSDependencies)
		{
			m_OSDependencies = *_Settings.m_OSDependencies;
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
		}
		if (_Settings.m_MemoryLimitMB)
		{
			m_MemoryLimitMB = *_Settings.m_MemoryLimitMB;
			o_ChangedSettings |= EEnvironmentSetting_MemoryLimit;
		}
		if (_Settings.m_CPULimit)
		{
			m_CPULimit = *_Settings.m_CPULimit;
			o_ChangedSettings |= EEnvironmentSetting_CPULimit;
		}
		if (_Settings.m_VMImage)
		{
			m_VMImage = *_Settings.m_VMImage;
			o_ChangedSettings |= EEnvironmentSetting_VMImage;
		}
		if (_Settings.m_VMBackend)
		{
			m_VMBackend = *_Settings.m_VMBackend;
			o_ChangedSettings |= EEnvironmentSetting_VMBackend;
		}
		if (_Settings.m_VMCPUCount)
		{
			m_VMCPUCount = *_Settings.m_VMCPUCount;
			o_ChangedSettings |= EEnvironmentSetting_VMCPUCount;
		}
		if (_Settings.m_VMMemoryMB)
		{
			m_VMMemoryMB = *_Settings.m_VMMemoryMB;
			o_ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
		}
		if (_Settings.m_VMDataDiskGB)
		{
			m_VMDataDiskGB = *_Settings.m_VMDataDiskGB;
			o_ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;
		}
	}

	auto CEnvironmentSettings::f_ChangedSettings(CEnvironmentSettings const &_Other) const -> EEnvironmentSetting
	{
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		if (m_Type != _Other.m_Type)
			ChangedSettings |= EEnvironmentSetting_Type;
		if (m_AgentApplication != _Other.m_AgentApplication)
			ChangedSettings |= EEnvironmentSetting_AgentApplication;
		if (m_ParentApplication != _Other.m_ParentApplication)
			ChangedSettings |= EEnvironmentSetting_ParentApplication;
		if (m_bAutoStart != _Other.m_bAutoStart)
			ChangedSettings |= EEnvironmentSetting_AutoStart;
		// Treat an empty runtime and the explicit platform default the same during settings comparison.
		auto fEffectiveRuntime = [](CStr const &_Runtime) -> CStr
			{
				if (!_Runtime.f_IsEmpty())
					return _Runtime;
#ifdef DPlatformFamily_macOS
				return "AppleContainer";
#else
				return "Docker";
#endif
			}
		;
		if (fEffectiveRuntime(m_ContainerRuntime) != fEffectiveRuntime(_Other.m_ContainerRuntime))
			ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
		if (m_ContainerImage != _Other.m_ContainerImage)
			ChangedSettings |= EEnvironmentSetting_ContainerImage;
		if (m_ContainerNetwork != _Other.m_ContainerNetwork)
			ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
		if (m_ContainerExtraMounts != _Other.m_ContainerExtraMounts)
			ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
		if (m_ContainerExtraArguments != _Other.m_ContainerExtraArguments)
			ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
		if (m_bContainerReadOnly != _Other.m_bContainerReadOnly)
			ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
		if (m_OSDependencies != _Other.m_OSDependencies)
			ChangedSettings |= EEnvironmentSetting_OSDependencies;
		if (m_MemoryLimitMB != _Other.m_MemoryLimitMB)
			ChangedSettings |= EEnvironmentSetting_MemoryLimit;
		if (m_CPULimit != _Other.m_CPULimit)
			ChangedSettings |= EEnvironmentSetting_CPULimit;
		if (m_VMImage != _Other.m_VMImage)
			ChangedSettings |= EEnvironmentSetting_VMImage;
		if (m_VMBackend != _Other.m_VMBackend)
			ChangedSettings |= EEnvironmentSetting_VMBackend;
		if (m_VMCPUCount != _Other.m_VMCPUCount)
			ChangedSettings |= EEnvironmentSetting_VMCPUCount;
		if (m_VMMemoryMB != _Other.m_VMMemoryMB)
			ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
		if (m_VMDataDiskGB != _Other.m_VMDataDiskGB)
			ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;

		return ChangedSettings;
	}

	CEnvironmentTraits CEnvironmentSettings::f_Traits() const
	{
		CStr HostPlatform = DMalterlibCloudPlatform;
		CStr Architecture = HostPlatform.f_Extract(HostPlatform.f_FindReverse("-") + 1);

		CEnvironmentTraits Traits;

		switch (m_Type)
		{
		case CAppManagerInterface::EEnvironmentType_Local: Traits.m_GuestPlatform = HostPlatform; break;
		case CAppManagerInterface::EEnvironmentType_VM:
			Traits.m_GuestPlatform = "macOS-{}"_f << Architecture;
			Traits.m_GuestDataRoot = CStr("/Volumes") / gc_pEnvironmentVMDataVolumeName;
			Traits.m_bRunsInGuest = true;
			Traits.m_bHasWindow = true;
			Traits.m_bHasMachineBundle = true;
			Traits.m_bAgentPatchesOS = true;
			Traits.m_bAgentKeepsLaunchID = true;
			Traits.m_bAgentShutsDownMachine = true;
			break;
		case CAppManagerInterface::EEnvironmentType_Container:
			Traits.m_GuestPlatform = "Linux-{}"_f << Architecture;
			Traits.m_GuestDataRoot = gc_pContainerDataRoot;
			Traits.m_bRunsInGuest = true;
			Traits.m_bHasContainer = true;
			Traits.m_bReadOnlyRoot = m_bContainerReadOnly;
			Traits.m_bAgentPatchesOS = !m_bContainerReadOnly;
			Traits.m_bReportsMounts = true;
			Traits.m_bHasImagePull = true;
			Traits.m_bHasShell = true;
			break;
		}

		return Traits;
	}

	bool CEnvironmentSettings::f_Validate(CStr &o_Error) const
	{
		auto fError = [&](CStr const &_Error)
			{
				o_Error = _Error;
				return false;
			}
		;

		if (m_Type > CAppManagerInterface::EEnvironmentType_Container)
			return fError("Unknown environment type");

		constexpr fp64 c_MaxCPULimit = 1000000.0;
		if (!(m_CPULimit >= 0.0) || m_CPULimit > c_MaxCPULimit)
			return fError("The CPU limit is out of range");

		{
#ifdef DPlatformFamily_macOS
			bool bKnownRuntime = m_ContainerRuntime.f_IsEmpty() || m_ContainerRuntime == "AppleContainer" || m_ContainerRuntime == "Colima";
#else
			bool bKnownRuntime = m_ContainerRuntime.f_IsEmpty() || m_ContainerRuntime == "Docker";
#endif
			if (!bKnownRuntime)
				return fError(fg_Format("'{}' is not a supported container runtime on this host", m_ContainerRuntime));
		}

		if (m_Type == CAppManagerInterface::EEnvironmentType_Container)
		{
			if (m_ContainerImage.f_IsEmpty())
				return fError("For container environments you must specify a container image");
			else if (m_ContainerImage.f_StartsWith("-"))
				return fError(fg_Format("'{}' is not a valid container image", m_ContainerImage));
			else if (!m_VMImage.f_IsEmpty())
				return fError("For container environments you cannot specify a VM image");

			// The runtimes resolve relative paths in different directories, so the checks that protect encrypted storage could not compare them
			for (auto &Mount : m_ContainerExtraMounts)
			{
				auto &HostPath = m_ContainerExtraMounts.fs_GetKey(Mount);
				if (!NFile::CFile::fs_IsPathAbsolute(HostPath))
					return fError(fg_Format("The host path '{}' of an extra mount must be absolute", HostPath));

#ifndef DPlatformFamily_Windows
				// The path functions treat a backslash as a separator, but here it is part of a name. The runtimes end the host path at a colon.
				if (HostPath.f_FindChar('\\') >= 0 || HostPath.f_FindChar(':') >= 0)
					return fError(fg_Format("The host path '{}' of an extra mount cannot contain backslashes or colons", HostPath));
#endif

				// The agent changes owners and deletes files there, which must not reach files of the host. Options can follow the path after a colon.
				aint iOptions = Mount.f_FindChar(':');
				if (!Mount.f_StartsWith("/"))
					return fError(fg_Format("The path '{}' of an extra mount in the container must be absolute", Mount));

				CStr GuestPath = fg_NormalizeGuestPath(iOptions < 0 ? Mount : Mount.f_Left(iOptions));
				for (auto *pReserved : {gc_pContainerDataRoot, gc_pContainerAgentRoot})
				{
					if (GuestPath == pReserved || GuestPath.f_StartsWith(CStr(pReserved) + "/"))
						return fError(fg_Format("The path '{}' in the container belongs to the AppManager, so extra mounts cannot use it", Mount));
				}
			}

			bool bAppleContainer = m_ContainerRuntime == "AppleContainer";
#ifdef DPlatformFamily_macOS
			if (m_ContainerNetwork == "none")
				return fError("The agents of containers on this host reach the AppManager over the network, so the network mode none is only for Linux");

			bAppleContainer = bAppleContainer || m_ContainerRuntime.f_IsEmpty();
#endif
			if (bAppleContainer && m_CPULimit.f_Fraction() != 0.0)
				return fError("The Apple container runtime only allocates a whole number of CPUs");

			// An Apple container volume is outside the parent application's storage.
			if (bAppleContainer && !m_ParentApplication.f_IsEmpty())
				return fError("Environments with a parent application need the Colima container runtime on this host");
		}
		else if (m_bContainerReadOnly || !m_ContainerNetwork.f_IsEmpty())
			return fError("The container network and the read-only root filesystem only apply to container environments");
		else if (!m_ContainerExtraMounts.f_IsEmpty() || !m_ContainerExtraArguments.f_IsEmpty())
			return fError("The extra mounts and extra arguments only apply to container environments");
		else if (m_Type == CAppManagerInterface::EEnvironmentType_VM)
		{
			if (m_VMImage.f_IsEmpty())
				return fError("For VM environments you must specify a VM image");
			else if (!CVersionManager::fs_IsValidApplicationName(m_VMImage))
				return fError(fg_Format("'{}' is not a valid VM image name", m_VMImage));
			else if (!m_ContainerImage.f_IsEmpty())
				return fError("For VM environments you cannot specify a container image");
			else if (m_MemoryLimitMB || m_CPULimit != 0.0)
				return fError("The memory and CPU limits only apply to container environments. Use --vm-memory and --vm-cpu-count for a VM");
		}
		else if (m_Type == CAppManagerInterface::EEnvironmentType_Local)
		{
			if (!m_ContainerImage.f_IsEmpty())
				return fError("For local environments you cannot specify a container image");
			else if (!m_VMImage.f_IsEmpty())
				return fError("For local environments you cannot specify a VM image");
			else if (m_MemoryLimitMB || m_CPULimit != 0.0)
				return fError("The memory and CPU limits only apply to container environments");
		}

		return true;
	}

	void CEnvironmentSettings::f_AddPermissionQueries
		(
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions
			, EEnvironmentSetting _ChangedSettings
			, EEnvironmentType _Type
		)
		const
	{
		bool bOtherNetwork = !m_ContainerNetwork.f_IsEmpty() && m_ContainerNetwork != "bridge" && m_ContainerNetwork != "none" && m_ContainerNetwork != "default";

		bool bHostAccess
			= ((_ChangedSettings & EEnvironmentSetting_ContainerExtraMounts) && !m_ContainerExtraMounts.f_IsEmpty())
			|| ((_ChangedSettings & EEnvironmentSetting_ContainerExtraArguments) && !m_ContainerExtraArguments.f_IsEmpty())
			|| ((_ChangedSettings & EEnvironmentSetting_ContainerNetwork) && bOtherNetwork)
			|| ((_ChangedSettings & EEnvironmentSetting_OSDependencies) && !m_OSDependencies.f_IsEmpty() && _Type == CAppManagerInterface::EEnvironmentType_Local)
		;

		if (bHostAccess)
			o_Permissions["HostAccess"] = {CPermissionQuery{"AppManager/EnvironmentHostAccess"}.f_Description("Give environments access to the host in AppManager")};

		auto fAddApplication = [&](CStr const &_Name, EEnvironmentSetting _Setting, CStr const &_Application)
			{
				if (!(_ChangedSettings & _Setting) || _Application.f_IsEmpty())
					return;

				o_Permissions[_Name] = {CPermissionQuery{"AppManager/AppAll", "AppManager/App/{}"_f << _Application}.f_Description("Access application {} in AppManager"_f << _Application)};
			}
		;

		fAddApplication("AgentApplication", EEnvironmentSetting_AgentApplication, m_AgentApplication);
		fAddApplication("ParentApplication", EEnvironmentSetting_ParentApplication, m_ParentApplication);
	}
}
