// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomData>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"

namespace NMib::NCloud
{
	// Restrict the provisioned user field to names that the SSH client and guest account tools can safely accept as arguments.
	bool fg_AppManager_IsValidVMProvisionUsername(NStr::CStr const &_Username)
	{
		constexpr umint c_MaxLength = 32;

		umint Length = _Username.f_GetLen();
		if (Length == 0 || Length > c_MaxLength)
			return false;

		ch8 const *pUsername = _Username.f_GetStr();
		for (umint iCharacter = 0; iCharacter < Length; ++iCharacter)
		{
			ch8 Character = pUsername[iCharacter];
			if ((Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z') || Character == '_')
				continue;

			if (iCharacter > 0 && ((Character >= '0' && Character <= '9') || Character == '-' || Character == '.'))
				continue;

			return false;
		}

		return true;
	}
}

namespace NMib::NCloud::NAppManager
{
	CStr fg_GenerateVMMACAddress()
	{
		uint8 Bytes[6];
		NCryptography::fg_GenerateRandomData(Bytes, sizeof(Bytes));

		Bytes[0] = uint8((Bytes[0] | 0x02) & 0xFE);

		ch8 const *pHexDigits = "0123456789abcdef";

		CStr Address;
		for (umint iByte = 0; iByte < 6; ++iByte)
		{
			if (iByte)
				Address += ":";

			ch8 Hex[3] = {pHexDigits[Bytes[iByte] >> 4], pHexDigits[Bytes[iByte] & 0xF], 0};
			Address += Hex;
		}

		return Address;
	}

	NVirtualization::CVirtualMachineConfig fg_BuildEnvironmentVMConfig(CEnvironmentInstanceConfig const &_Instance)
	{
		NVirtualization::CVirtualMachineConfig Config;
		Config.m_BundleDirectory = _Instance.m_VMBundleDirectory;
		Config.m_CPUCount = _Instance.m_Settings.m_VMCPUCount;
		Config.m_MemoryMB = _Instance.m_Settings.m_VMMemoryMB;

		Config.m_bGraphics = true;

		// Use a separate persistent data disk for applications. It survives replacement of the system image and avoids requiring access to
		// virtiofs shares.
		{
			auto &DataDisk = Config.m_DataDisks.f_Insert();
			DataDisk.m_ImagePath = _Instance.m_StorageDirectory / "DataDisk.img";
			DataDisk.m_SizeGB = _Instance.m_Settings.m_VMDataDiskGB ? _Instance.m_Settings.m_VMDataDiskGB : 64;
			DataDisk.m_DeviceIdentifier = gc_pEnvironmentVMDataVolumeName;
		}

		Config.m_Network = NVirtualization::EVirtualMachineNetwork_Isolated;
		Config.m_HostSocketForwards.f_Insert({.m_Port = gc_EnvironmentVMAgentHostPort, .m_SocketPath = _Instance.m_AgentSocketPath});
		Config.m_MACAddress = _Instance.m_State.m_VMMACAddress;

		return Config;
	}

	TCFuture<NVirtualization::CMacOSGuestProvisioning> fg_LoadVMImageProvisioning(CStr _BundleDirectory)
	{
		CStr Contents;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			CStr ProvisioningPath = fg_Format("{}/Provisioning.json", _BundleDirectory);
			Contents = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [ProvisioningPath]() -> CStr
					{
						if (!CFile::fs_FileExists(ProvisioningPath))
							return {};

						return CFile::fs_ReadStringFromFile(ProvisioningPath);
					}
				)
			;
		}

		NVirtualization::CMacOSGuestProvisioning Provisioning;
		if (Contents.f_IsEmpty())
			co_return Provisioning;

		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse image provisioning");

			CEJsonSorted Json = CEJsonSorted::fs_FromString(Contents);

			Provisioning.m_Username = Json["Username"].f_AsString();
			Provisioning.m_Password = Json["Password"].f_AsString();
			Provisioning.m_FullName = Json["FullName"].f_AsString();
			Provisioning.m_bAutoLogin = Json["AutoLogin"].f_AsBoolean(true);
			Provisioning.m_bEnableRemoteLogin = Json["EnableRemoteLogin"].f_AsBoolean(true);
		}

		if (!Provisioning.m_Username.f_IsEmpty() && !fg_AppManager_IsValidVMProvisionUsername(Provisioning.m_Username))
			co_return DMibErrorInstance("The image provisioning names an invalid account '{}'"_f << Provisioning.m_Username);

		co_return Provisioning;
	}

#ifdef DPlatformFamily_macOS
	CEJsonSorted fg_BuildVMWindowConfig(NVirtualization::CVirtualMachineConfig const &_Config, CStr const &_Backend, CStr const &_Title)
	{
		CEJsonSorted Json;
		Json["BundleDirectory"] = _Config.m_BundleDirectory;
		Json["Backend"] = _Backend;
		Json["CPUCount"] = (int64)_Config.m_CPUCount;
		Json["MemoryMB"] = (int64)_Config.m_MemoryMB;
		Json["MACAddress"] = _Config.m_MACAddress;
		Json["Isolated"] = _Config.m_Network == NVirtualization::EVirtualMachineNetwork_Isolated;
		Json["Title"] = _Title;

		auto &HostSocketForwards = Json["HostSocketForwards"];
		HostSocketForwards.f_Array();
		for (auto &Forward : _Config.m_HostSocketForwards)
		{
			CEJsonSorted ForwardJson(EJsonType_Object);
			ForwardJson["Port"] = (int64)Forward.m_Port;
			ForwardJson["SocketPath"] = Forward.m_SocketPath;
			HostSocketForwards.f_Insert(fg_Move(ForwardJson));
		}

		auto &SharedFolders = Json["SharedFolders"];
		SharedFolders.f_Object();
		for (auto &SharedFolder : _Config.m_SharedFolders)
			SharedFolders[_Config.m_SharedFolders.fs_GetKey(SharedFolder)] = SharedFolder;

		auto &DataDisks = Json["DataDisks"];
		DataDisks.f_Array();
		for (auto &DataDisk : _Config.m_DataDisks)
		{
			CEJsonSorted DataDiskJson(EJsonType_Object);
			DataDiskJson["ImagePath"] = DataDisk.m_ImagePath;
			DataDiskJson["SizeGB"] = (int64)DataDisk.m_SizeGB;
			DataDiskJson["DeviceIdentifier"] = DataDisk.m_DeviceIdentifier;
			DataDisks.f_Insert(fg_Move(DataDiskJson));
		}

		if (_Config.m_Provisioning)
		{
			auto &Provisioning = Json["Provisioning"];
			Provisioning["Username"] = _Config.m_Provisioning.m_Username;
			Provisioning["Password"] = _Config.m_Provisioning.m_Password;
			Provisioning["FullName"] = _Config.m_Provisioning.m_FullName;
			Provisioning["AutoLogin"] = _Config.m_Provisioning.m_bAutoLogin;
			Provisioning["EnableRemoteLogin"] = _Config.m_Provisioning.m_bEnableRemoteLogin;
		}

		return Json;
	}

	NVirtualization::CVirtualMachineConfig fg_ParseVMWindowConfig(CEJsonSorted const &_Params, NVirtualization::EVirtualizationBackend &o_Backend, CStr &o_Title)
	{
		NVirtualization::CVirtualMachineConfig Config;
		Config.m_BundleDirectory = _Params["BundleDirectory"].f_String();
		Config.m_CPUCount = (uint32)_Params["CPUCount"].f_AsInteger();
		Config.m_MemoryMB = (uint64)_Params["MemoryMB"].f_AsInteger();
		Config.m_MACAddress = _Params["MACAddress"].f_AsString();
		if (_Params["Isolated"].f_AsBoolean(false))
			Config.m_Network = NVirtualization::EVirtualMachineNetwork_Isolated;

		if (auto *pHostSocketForwards = _Params.f_GetMember("HostSocketForwards"))
		{
			for (auto &ForwardJson : pHostSocketForwards->f_Array())
			{
				auto &Forward = Config.m_HostSocketForwards.f_Insert();
				Forward.m_Port = (uint32)ForwardJson["Port"].f_AsInteger();
				Forward.m_SocketPath = ForwardJson["SocketPath"].f_AsString();
			}
		}

		if (auto *pSharedFolders = _Params.f_GetMember("SharedFolders"))
		{
			for (auto &SharedFolder : pSharedFolders->f_Object())
				Config.m_SharedFolders[SharedFolder.f_Name()] = SharedFolder.f_Value().f_String();
		}

		if (auto *pDataDisks = _Params.f_GetMember("DataDisks"))
		{
			for (auto &DataDiskJson : pDataDisks->f_Array())
			{
				auto &DataDisk = Config.m_DataDisks.f_Insert();
				DataDisk.m_ImagePath = DataDiskJson["ImagePath"].f_AsString();
				DataDisk.m_SizeGB = (uint64)DataDiskJson["SizeGB"].f_AsInteger();
				DataDisk.m_DeviceIdentifier = DataDiskJson["DeviceIdentifier"].f_AsString();
			}
		}

		if (auto *pProvisioning = _Params.f_GetMember("Provisioning"))
		{
			Config.m_Provisioning.m_Username = (*pProvisioning)["Username"].f_AsString();
			Config.m_Provisioning.m_Password = (*pProvisioning)["Password"].f_AsString();
			Config.m_Provisioning.m_FullName = (*pProvisioning)["FullName"].f_AsString();
			Config.m_Provisioning.m_bAutoLogin = (*pProvisioning)["AutoLogin"].f_AsBoolean(true);
			Config.m_Provisioning.m_bEnableRemoteLogin = (*pProvisioning)["EnableRemoteLogin"].f_AsBoolean(true);
		}

		o_Backend = NVirtualization::EVirtualizationBackend_Default;
		if (_Params["Backend"].f_AsString() == "MacOSVirtualization")
			o_Backend = NVirtualization::EVirtualizationBackend_MacOSVirtualization;

		o_Title = _Params["Title"].f_AsString();

		return Config;
	}
#endif
}
