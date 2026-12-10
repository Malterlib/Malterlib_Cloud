// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Atomic/Atomic>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include <Mib/Cryptography/RandomData>
#include <Mib/Daemon/Daemon>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	// Accept portable account names that the host SSH client and guest account tools cannot parse as options.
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
	namespace
	{
		CStr fg_GenerateVMMACAddress()
		{
			uint8 Bytes[6];
			NCryptography::fg_GenerateRandomData(Bytes, sizeof(Bytes));

			// Locally administered unicast MAC address.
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
	}

	CStr CAppManagerActor::fp_GetEnvironmentVMBundleDirectory(CEnvironment const &_Environment)
	{
		CStr VMImagesBaseDirectory = mp_State.m_RootDirectory;
		if (auto pParentApplication = fp_GetEnvironmentParentApplication(_Environment))
			VMImagesBaseDirectory = pParentApplication->f_GetDirectory();

		return fg_Format("{}/{}/{}", VMImagesBaseDirectory, mcp_pVMImagesDirectory, _Environment.m_Settings.m_VMImage);
	}

	NVirtualization::CVirtualMachineConfig CAppManagerActor::fp_BuildEnvironmentVMConfig(CEnvironment &_Environment)
	{
		NVirtualization::CVirtualMachineConfig Config;
		Config.m_BundleDirectory = fp_GetEnvironmentVMBundleDirectory(_Environment);
		Config.m_CPUCount = _Environment.m_Settings.m_VMCPUCount;
		Config.m_MemoryMB = _Environment.m_Settings.m_VMMemoryMB;

		// First boot needs a graphics device to log in the provisioned user and start SSH.
		Config.m_bGraphics = true;

		// macOS treats virtiofs shares as network volumes that require Full Disk Access. A persistent local data disk also survives recreation
		// of the guest image bundle.
		{
			auto &DataDisk = Config.m_DataDisks.f_Insert();
			DataDisk.m_ImagePath = fp_GetEnvironmentStorageDirectory(_Environment) / "DataDisk.img";
			DataDisk.m_SizeGB = _Environment.m_Settings.m_VMDataDiskGB ? _Environment.m_Settings.m_VMDataDiskGB : 64;
			DataDisk.m_DeviceIdentifier = mcp_pEnvironmentDataVolumeName;
		}

		// The guest network can reach the internet but cannot reach the host. The agent and its applications connect through virtio.
		Config.m_Network = NVirtualization::EVirtualMachineNetwork_Isolated;
		Config.m_HostSocketForwards.f_Insert({.m_Port = mcp_VMAgentHostPort, .m_SocketPath = fp_GetEnvironmentAgentSocketPath(_Environment)});
		Config.m_MACAddress = _Environment.m_VMMACAddress;

		return Config;
	}

	TCFuture<NVirtualization::CMacOSGuestProvisioning> CAppManagerActor::fp_LoadVMImageProvisioning(CStr _BundleDirectory)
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
	CEJsonSorted fg_AppManager_BuildVMWindowConfig(NVirtualization::CVirtualMachineConfig const &_Config, CStr const &_Backend, CStr const &_Title)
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

	NVirtualization::CVirtualMachineConfig fg_AppManager_ParseVMWindowConfig(CEJsonSorted const &_Params, NVirtualization::EVirtualizationBackend &o_Backend, CStr &o_Title)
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

	// Runs the guest display in the invoking user's graphical session. _Request contains the window configuration. Replies when the window
	// closes, with Started telling whether the VM of the window started and Error describing a failure.
	TCFuture<CEJsonSorted> fg_AppManager_HandleEnvironmentWindowRequest(CEJsonSorted _Params, CEJsonSorted _Request, NStorage::TCSharedPointer<CRunLoop> _pRunLoop)
	{
		using namespace NVirtualization;

		struct CWindowRun
		{
			CVirtualMachineConfig m_Config;
			EVirtualizationBackend m_Backend = EVirtualizationBackend_Default;
			CStr m_Title;
			TCPromise<CEJsonSorted> m_Promise;
		};

		TCPromiseFuturePair<CEJsonSorted> Done;

		NStorage::TCSharedPointer<CWindowRun> pRun = fg_Construct();
		pRun->m_Promise = Done.m_Promise;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Invalid VM window configuration");
			pRun->m_Config = fg_AppManager_ParseVMWindowConfig(_Request, pRun->m_Backend, pRun->m_Title);
		}

		// The window requires the main thread of the command-line process, which waits on its run loop while the AppManager handles the command.
		_pRunLoop->f_Dispatcher()
			(
				[pRun](CConcurrencyThreadLocal &_ThreadLocal)
				{
					// The start completion runs on this thread before the window returns.
					bool bStarted = false;
					CStr Error = fg_RunVirtualMachineWindow
						(
							pRun->m_Backend
							, fg_Move(pRun->m_Config)
							, pRun->m_Title
							, EVirtualMachineWindowFlag_None
							, [&bStarted](CStr const &_GuestAddress)
							{
								bStarted = true;
							}
						)
					;

					CEJsonSorted Reply;
					Reply["Started"] = bStarted;
					Reply["Error"] = Error;
					pRun->m_Promise.f_SetResult(fg_Move(Reply));
				}
			)
		;

		co_return co_await fg_Move(Done.m_Future);
	}

	namespace
	{
		constexpr ch8 const gc_VMWindowRunningMarker[] = "MalterlibVMWindowRunning";
	}

	// The separate --vm-window-run process owns the guest display.
	uint32 fg_AppManager_RunVMWindowHost(CStr const &_ConfigPath)
	{
		using namespace NVirtualization;

		CStr Error;
		try
		{
			CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(_ConfigPath, true), _ConfigPath);

			EVirtualizationBackend Backend;
			CStr Title;
			CVirtualMachineConfig Config = fg_AppManager_ParseVMWindowConfig(Json, Backend, Title);

			Error = fg_RunVirtualMachineWindow
				(
					Backend
					, fg_Move(Config)
					, Title
					, EVirtualMachineWindowFlag_Host
					, [](CStr const &_GuestAddress)
					{
						// The AppManager treats the VM as running only after this marker, which also supplies the guest address.
						DMibConOut("{} {}\n", gc_VMWindowRunningMarker, _GuestAddress);
					}
				)
			;
		}
		catch (CException const &_Exception)
		{
			Error = "Failed to run the virtual machine window host: {}"_f << _Exception;
		}

		if (!Error.f_IsEmpty())
		{
			DMibConErrOut("{}\n", Error);
			return 1;
		}

		return 0;
	}

	namespace
	{
		struct CVMWindowHostRunningMarkerActor : public NProcess::CProcessLaunchActor
		{
			CVMWindowHostRunningMarkerActor(TCPromise<CStr> const &_RunningPromise);

		protected:
			bool fp_WillFilterOutput() override;
			void fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output) override;

		private:
			TCPromise<CStr> mp_RunningPromise; /// Resolves to the guest address when the host reports startup.
			bool mp_bRunning = false;
		};

		CVMWindowHostRunningMarkerActor::CVMWindowHostRunningMarkerActor(TCPromise<CStr> const &_RunningPromise)
			: mp_RunningPromise(_RunningPromise)
		{
		}

		bool CVMWindowHostRunningMarkerActor::fp_WillFilterOutput()
		{
			return true;
		}

		void CVMWindowHostRunningMarkerActor::fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output)
		{
			if (_OutputType != NProcess::EProcessLaunchOutputType_StdOut)
				return;

			aint iMarker = o_Output.f_Find(gc_VMWindowRunningMarker);
			if (mp_bRunning || iMarker < 0)
				return;

			mp_bRunning = true;

			CStr GuestAddress = o_Output.f_Extract(iMarker + aint(sizeof(gc_VMWindowRunningMarker) - 1));
			if (aint iLineEnd = GuestAddress.f_FindChar('\n'); iLineEnd >= 0)
				GuestAddress = GuestAddress.f_Left(iLineEnd);

			mp_RunningPromise.f_SetResult(CStr(GuestAddress.f_Trim()));
		}

		// The separate window process owns the VM and its display.
		struct CVMWindowHostActor : public NVirtualization::CVirtualMachineActor
		{
			CVMWindowHostActor(CStr &&_ConfigPath, CStr &&_WorkingDirectory, CStr &&_LogName);

			TCFuture<void> f_Start() override;
			TCFuture<void> f_Stop() override;
			TCFuture<bool> f_WaitForStop(fp64 _TimeoutSeconds) override;
			TCFuture<void> f_ForceStop() override;
			TCFuture<NVirtualization::EVirtualMachineState> f_GetState() override;
			TCFuture<NVirtualization::EVirtualMachineCapability> f_GetCapabilities() override;
			TCFuture<CStr> f_GetGuestAddress() override;

		protected:
			TCFuture<void> fp_Destroy() override;

		private:
			CStr mp_ConfigPath;
			CStr mp_GuestAddress;
			CStr mp_WorkingDirectory;
			CStr mp_LogName;
			TCActor<NProcess::CProcessLaunchActor> mp_Launch;
			CActorSubscription mp_LaunchSubscription;
			TCFuture<void> mp_ExitFuture;        /// Resolves when the window host exits or cannot launch.
			NVirtualization::EVirtualMachineState mp_State = NVirtualization::EVirtualMachineState_Stopped;
			bool mp_bHostLaunchFinished = false; /// The window host failed to launch or exited and cannot be signalled.
			umint mp_nForceStops = 0;            /// Lets a start that waits before it launches the window host see a force-stop meanwhile.
		};

		CVMWindowHostActor::CVMWindowHostActor(CStr &&_ConfigPath, CStr &&_WorkingDirectory, CStr &&_LogName)
			: mp_ConfigPath(fg_Move(_ConfigPath))
			, mp_WorkingDirectory(fg_Move(_WorkingDirectory))
			, mp_LogName(fg_Move(_LogName))
		{
		}

		TCFuture<void> CVMWindowHostActor::f_Start()
		{
			using namespace NVirtualization;

			if (mp_State == EVirtualMachineState_Running || mp_State == EVirtualMachineState_Starting)
				co_return {};

			mp_State = EVirtualMachineState_Starting;
			mp_bHostLaunchFinished = false;
			umint nForceStops = mp_nForceStops;

			// A stale window host can still hold the VM's auxiliary storage lock. Attempt to stop it before launching another.
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [ConfigPath = mp_ConfigPath]()
						{
							CStr ProgramPath = CFile::fs_GetProgramPath();

							CProcessLaunch::fs_KillProcesses
								(
									[&](NProcess::CProcessInfo const &_ProcessInfo) -> bool
									{
										if (_ProcessInfo.m_FullPath != ProgramPath)
											return false;

										for (auto const &Arg : _ProcessInfo.m_Args)
										{
											if (Arg == ConfigPath)
												return true;
										}

										return false;
									}
									, NProcess::EProcessInfoFlag_FullPath | NProcess::EProcessInfoFlag_Args
								)
							;
						}
					)
					.f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop a stale virtual machine window host")
				;
			}

			// A force-stop during the wait found no window host to kill, so the start must not launch one afterwards
			if (mp_nForceStops != nForceStops)
			{
				mp_State = EVirtualMachineState_Stopped;
				co_return DMibErrorInstance("The virtual machine was force-stopped while it started");
			}

			TCPromiseFuturePair<CStr> RunningPromise;
			TCPromiseFuturePair<void> ExitPromise;

			mp_Launch = fg_ConstructActor<CVMWindowHostRunningMarkerActor>(RunningPromise.m_Promise);
			mp_ExitFuture = fg_Move(ExitPromise.m_Future);

			auto Promise = RunningPromise.m_Promise;
			auto HostExitPromise = ExitPromise.m_Promise;
			CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
				(
					CFile::fs_GetProgramPath()
					, fg_CreateVector<CStr>("--vm-window-run", "--config", mp_ConfigPath)
					, mp_WorkingDirectory
					, [this, Promise, HostExitPromise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
					{
						switch (_State.f_GetTypeID())
						{
						case NProcess::EProcessLaunchState_Launched: break;
						case NProcess::EProcessLaunchState_LaunchFailed:
							{
								auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
								mp_bHostLaunchFinished = true;
								if (!Promise.f_IsSet())
									Promise.f_SetException(DMibErrorInstance("Failed to launch the window host: {}"_f << LaunchError).f_ExceptionPointer());
								if (!HostExitPromise.f_IsSet())
									HostExitPromise.f_SetResult();
							}
							break;
						case NProcess::EProcessLaunchState_Exited:
							{
								auto ExitStatus = _State.f_Get<NProcess::EProcessLaunchState_Exited>();
								mp_bHostLaunchFinished = true;
								if (!Promise.f_IsSet())
									Promise.f_SetException(DMibErrorInstance("The window host exited with '{}' before the machine started"_f << ExitStatus).f_ExceptionPointer());
								if (!HostExitPromise.f_IsSet())
									HostExitPromise.f_SetResult();
							}
							break;
						}
					}
				)
			;
			Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
			Launch.m_LogName = mp_LogName;

			auto LaunchSubscription = co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_Launch, Launch, fg_ThisActor(this)).f_Wrap();
			if (!LaunchSubscription)
			{
				mp_State = EVirtualMachineState_Failed;
				co_return LaunchSubscription.f_GetException();
			}

			mp_LaunchSubscription = fg_Move(*LaunchSubscription);

			auto Result = co_await fg_Move(RunningPromise.m_Future).f_Timeout(120.0, "Timed out waiting for the virtual machine window host to start the machine").f_Wrap();

			if (!Result)
			{
				mp_State = EVirtualMachineState_Failed;
				co_return Result.f_GetException();
			}

			mp_GuestAddress = fg_Move(*Result);
			mp_State = EVirtualMachineState_Running;

			co_return {};
		}

		TCFuture<void> CVMWindowHostActor::f_Stop()
		{
			using namespace NVirtualization;

			if (!mp_Launch)
			{
				mp_State = EVirtualMachineState_Stopped;
				co_return {};
			}

			mp_State = EVirtualMachineState_Stopping;

			if (!mp_bHostLaunchFinished)
			{
				// The signal requests guest shutdown. The window host then exits when the guest stops.
				co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_StopProcess).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the virtual machine window host");
			}

			co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the virtual machine window host launch");

			mp_LaunchSubscription.f_Clear();
			mp_State = EVirtualMachineState_Stopped;

			co_return {};
		}

		TCFuture<bool> CVMWindowHostActor::f_WaitForStop(fp64 _TimeoutSeconds)
		{
			using namespace NVirtualization;

			if (!mp_Launch || !mp_ExitFuture.f_IsValid())
				co_return true;

			// Wait for the window host to exit on its own after its VM stops.
			auto Result = co_await fg_Move(mp_ExitFuture).f_Timeout(_TimeoutSeconds, "Timed out waiting for the virtual machine to stop").f_Wrap();

			co_return (bool)Result;
		}

		TCFuture<void> CVMWindowHostActor::f_ForceStop()
		{
			using namespace NVirtualization;

			++mp_nForceStops;

			if (!mp_Launch)
			{
				mp_State = EVirtualMachineState_Stopped;
				co_return {};
			}

			mp_State = EVirtualMachineState_Stopping;

			if (!mp_bHostLaunchFinished)
			{
				// Killing the window host also kills its VM. A launch that hasn't reported its process yet queues the kill, where a signal would be
				// dropped and a stop would only ask the guest to shut down.
				co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill the virtual machine window host")
				;
			}

			co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the virtual machine window host launch");

			mp_LaunchSubscription.f_Clear();
			mp_State = EVirtualMachineState_Stopped;

			co_return {};
		}

		TCFuture<NVirtualization::EVirtualMachineState> CVMWindowHostActor::f_GetState()
		{
			co_return mp_State;
		}

		TCFuture<NVirtualization::EVirtualMachineCapability> CVMWindowHostActor::f_GetCapabilities()
		{
			using namespace NVirtualization;

			co_return EVirtualMachineCapability_SharedFolders | EVirtualMachineCapability_MacOSGuests;
		}

		TCFuture<CStr> CVMWindowHostActor::f_GetGuestAddress()
		{
			co_return mp_GuestAddress;
		}

		TCFuture<void> CVMWindowHostActor::fp_Destroy()
		{
			if (mp_Launch)
				co_await f_Stop().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the virtual machine window host at destroy");

			co_return co_await CActor::fp_Destroy();
		}
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_VMSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/VMSettings"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Change VM settings in AppManager", Permissions, CallingHostInfo) % "Permission denied changing VM settings" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(VM settings, command)", Permissions["Command"]);

		bool bWindow = mp_bVMWindow;
		if (auto *pValue = _Params.f_GetMember("Window"))
			bWindow = pValue->f_AsBoolean(false);

		if (bWindow == mp_bVMWindow)
		{
			co_await _pCommandLine->f_StdOut("Window: {}\n"_f << (mp_bVMWindow ? "true" : "false"));
			co_return 0;
		}

		// Apply the changed window setting by restarting eligible VMs because a running VM cannot move between host processes. VMs owned by an
		// --environment-window client stay with that client.
		TCVector<TCSharedPointer<CEnvironment>> RestartEnvironments;
		TCVector<CStr> RestartNames;
		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM || pEnvironment->m_bWindowOpen)
				continue;

			if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
				continue;

			RestartEnvironments.f_Insert(fg_TempCopy(pEnvironment));
			RestartNames.f_Insert(pEnvironment->m_Name);
		}

		co_await fp_CheckEnvironmentRestartAccess(fg_Move(RestartNames), "Restart environments to apply VM settings in AppManager", CallingHostInfo);

		mp_bVMWindow = bWindow;
		mp_State.m_StateDatabase.m_Data["VMSettings"]["Window"] = mp_bVMWindow;

		co_await mp_State.m_StateDatabase.f_Save();

		// Continue restarting affected environments after saving the setting even if the client disconnects.
		bool bConnected = co_await fp_CommandLineProgress(_pCommandLine, true, "Window: {}\n"_f << (mp_bVMWindow ? "true" : "false"), false);

		co_return co_await fp_RestartEnvironmentsForSettings(fg_Move(RestartEnvironments), _pCommandLine, bConnected);
	}

#endif

	TCFuture<void> CAppManagerActor::fp_StartEnvironmentVM(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		using namespace NVirtualization;

		auto &Settings = _pEnvironment->m_Settings;

		EVirtualizationBackend Backend = EVirtualizationBackend_Default;
		if (Settings.m_VMBackend == "MacOSVirtualization")
			Backend = EVirtualizationBackend_MacOSVirtualization;
		else if (!Settings.m_VMBackend.f_IsEmpty())
		{
			CStr Error = "Cannot start environment '{}': unknown VM backend '{}'"_f << _pEnvironment->m_Name << Settings.m_VMBackend;
			_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(Error);
		}

		if (!fg_IsVirtualizationBackendAvailable(Backend))
		{
			CStr Error = "Cannot start environment '{}': no virtualization backend is available on this host"_f << _pEnvironment->m_Name;
			_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(Error);
		}

		CStr BundleDirectory = fp_GetEnvironmentVMBundleDirectory(*_pEnvironment);

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (!bBundleExists)
		{
			CStr Error = "Cannot start environment '{}': VM image bundle '{}' does not exist"_f << _pEnvironment->m_Name << BundleDirectory;
			_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(Error);
		}

		if (mp_CreatingVMImageBundles.f_FindEqual(BundleDirectory.f_LowerCase()))
		{
			CStr Error = "Cannot start environment '{}': VM image bundle '{}' is being created"_f << _pEnvironment->m_Name << BundleDirectory;
			_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(Error);
		}

		// Check for cancellation after each suspension until the VM starts.
		auto fCheckAbort = [&]() -> CExceptionPointer
			{
				if (_pEnvironment->m_bDeleted)
					return DMibErrorInstance("Environment has been deleted").f_ExceptionPointer();

				if (_pEnvironment->m_bRemoving || _pEnvironment->m_bStartAbortRequested || mp_bStoppingApp)
					return DMibErrorInstance("The start of environment '{}' was aborted"_f << _pEnvironment->m_Name).f_ExceptionPointer();

				return nullptr;
			}
		;

		_pEnvironment->f_SetStatus("Starting VM", CAppManagerInterface::EStatusSeverity_Warning);

		NWeb::NHTTP::CUrl AgentAddress;
		CStr AgentExecutable;
		CMacOSGuestProvisioning Provisioning;
		bool bCanBootstrap = false;
		CStr ConnectSettings;

		// Teardown of any previous VM must finish even if the new start is cancelled.
		{
			auto OnResume = co_await fg_OnResume
				(
					[&]() -> CExceptionPointer
					{
						return fCheckAbort();
					}
				)
			;

			AgentAddress = co_await (fp_EnsureEnvironmentListen(_pEnvironment) % "Failed to add environment listen");

			// Check agent files before booting so a VM cannot start with nothing to install.
			TCSharedPointer<CStr> pError = fg_Construct();
			AgentExecutable = co_await fp_GetEnvironmentAgentExecutable(_pEnvironment, pError);

			if (AgentExecutable.f_IsEmpty())
			{
				_pEnvironment->f_SetStatus(*pError, CAppManagerInterface::EStatusSeverity_Error);
				co_return DMibErrorInstance(*pError);
			}

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				_pEnvironment->m_VMAgentDesiredFingerprint = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [AgentExecutable]() -> CStr
						{
							// Agent files can change even when the executable does not.
							CStr AgentDirectory = CFile::fs_GetPath(AgentExecutable);
							CStr ExecutableName = CFile::fs_GetFile(AgentExecutable);

							CStr Fingerprint;
							for (auto &File : {ExecutableName, CStr("MalterlibHelper"), CFile::fs_GetFileNoExt(ExecutableName) + "VersionInfo.json", CStr("AppManagerSettings.json")})
							{
								if (!CFile::fs_FileExists(AgentDirectory / File))
									continue;

								Fingerprint += "{}:{}:{}\n"_f << File << CFile::fs_GetFileSize(AgentDirectory / File) << CFile::fs_GetWriteTime(AgentDirectory / File).f_GetSeconds();
							}

							return Fingerprint;
						}
					)
				;
			}

			// The guest applies image provisioning only on the first boot after restore.
			Provisioning = co_await fp_LoadVMImageProvisioning(BundleDirectory);

			bCanBootstrap = (bool)Provisioning && Provisioning.m_bEnableRemoteLogin;

			// Only SSH provisioning can install a new launch ID and ticket. Without provisioning, only an agent already installed for this
			// environment can connect.
			if (!bCanBootstrap && _pEnvironment->m_VMAgentLaunchID.f_IsEmpty())
			{
				CStr Error = "Environment '{}' has no agent installed in its guest, and the VM image carries no provisioning credentials with remote login to "
					"install one"_f
					<< _pEnvironment->m_Name
				;
				_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
				co_return DMibErrorInstance(Error);
			}

			// Reuse the installed launch ID when the files match by size and second-resolution write time, or when provisioning is unavailable.
			// A new launch ID prevents the outdated agent from registering.
			if (!_pEnvironment->m_VMAgentLaunchID.f_IsEmpty() && (!bCanBootstrap || _pEnvironment->m_VMAgentFingerprint == _pEnvironment->m_VMAgentDesiredFingerprint))
				_pEnvironment->m_LaunchID = _pEnvironment->m_VMAgentLaunchID;
			else
				_pEnvironment->m_LaunchID = fg_RandomID();

			// A VM agent starts as a daemon and has no standard-stream handshake, so it authenticates with a ticket.
			_pEnvironment->m_AgentTicketSubscription.f_Clear();
			{
				auto Ticket = co_await mp_State.m_TrustManager
					(
						&CDistributedActorTrustManager::f_GenerateConnectionTicket
						, AgentAddress
						, g_ActorFunctor / [_pEnvironment](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _CertificateRequest) -> TCFuture<void>
						{
							if (_pEnvironment->m_bDeleted)
								co_return DMibErrorInstance("Environment deleted");

							_pEnvironment->m_AgentHostID = _HostID;

							co_return {};
						}
						, nullptr
					)
				;

				_pEnvironment->m_AgentTicketSubscription = fg_Move(Ticket.m_NotificationsSubscription);

				// The agent forwards the guest socket over virtio. The host forwards that port to its environment listen address.
				CEJsonSorted ConnectJson;
				ConnectJson["Address"] = AgentAddress.f_Encode();
				ConnectJson["LaunchID"] = _pEnvironment->m_LaunchID;
				ConnectJson["Ticket"] = CStr(Ticket.m_Ticket.f_ToStringTicket());
				ConnectJson["HostPort"] = int64(mcp_VMAgentHostPort);
				ConnectJson["SocketPath"] = fp_GetEnvironmentAgentSocketPath(*_pEnvironment);

				// The agent must set the name before its distributed identity reads it. Only an SSH bootstrap writes these settings, so after a host
				// rename an agent that reconnects first keeps the old name until a later start bootstraps it.
				{
					CStr HostNameError;
					ConnectJson["EnvironmentHostName"] = fp_GetEnvironmentHostName(*_pEnvironment, HostNameError);
					if (!HostNameError.f_IsEmpty())
					{
						_pEnvironment->f_SetStatus(HostNameError, CAppManagerInterface::EStatusSeverity_Error);
						co_return DMibErrorInstance(HostNameError);
					}
				}

				ConnectSettings = ConnectJson.f_ToString();
			}

			// Preserve the guest's network identity across restarts.
			if (_pEnvironment->m_VMMACAddress.f_IsEmpty())
			{
				_pEnvironment->m_VMMACAddress = fg_GenerateVMMACAddress();

				co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save the environment MAC address");
			}
		}

		CVirtualMachineConfig Config = fp_BuildEnvironmentVMConfig(*_pEnvironment);
		Config.m_Provisioning = Provisioning;

		// A disconnected agent can leave the VM holding its disk open. Attempt to stop it before starting another VM.
		if (_pEnvironment->m_VMActor)
		{
			co_await fg_TempCopy(_pEnvironment->m_VMActor)(&NVirtualization::CVirtualMachineActor::f_Stop).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the previous environment virtual machine")
			;

			co_await fg_Move(_pEnvironment->m_VMActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the previous environment virtual machine");

			if (auto pException = fCheckAbort())
				co_return pException;
		}

#ifdef DPlatformFamily_macOS
		bool bWindow = mp_bVMWindow;
		if (bWindow && !fg_HasGraphicalSession())
		{
			bWindow = false;

			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "The VM window setting is on but no graphical session is available; starting environment '{}' without a window"
					, _pEnvironment->m_Name
				)
			;
		}

		if (bWindow)
		{
			// The window host runs with AppManager privileges. Application accounts must not be able to write its configuration.
			CStr ConfigPath = mp_State.m_RootDirectory / "VMWindow" / ("{}.json"_f << _pEnvironment->m_Name);
			CStr ConfigContents = fg_AppManager_BuildVMWindowConfig(Config, Settings.m_VMBackend, fg_Format("AppManager Environment '{}'", _pEnvironment->m_Name)).f_ToString();

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						g_Dispatch(BlockingActorCheckout)
						/ [ConfigPath, ConfigContents]()
						{
							// This configuration can contain the guest administrator password.
							CFile::fs_CreateDirectory(CFile::fs_GetPath(ConfigPath));
							CFile::fs_WriteStringToFile(ConfigPath, ConfigContents, true, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid);
						}
						% "Failed to write the window host configuration"
					)
				;
			}

			if (auto pException = fCheckAbort())
				co_return pException;

			_pEnvironment->m_VMActor = fg_ConstructActor<CVMWindowHostActor>(fg_Move(ConfigPath), CStr(mp_State.m_RootDirectory), "Environment/{}/VMWindow"_f << _pEnvironment->m_Name);
		}
		else
#endif
		{
			_pEnvironment->m_VMActor = fg_CreateVirtualMachine(Backend, fg_Move(Config));
		}

		auto StartResult = co_await _pEnvironment->m_VMActor(&CVirtualMachineActor::f_Start).f_Wrap();

		if (!StartResult)
		{
			_pEnvironment->f_SetStatus(fg_Format("Failed to start VM: {}", StartResult.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);
			fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its start failed");
			co_return StartResult.f_GetException();
		}

		// The operation that requested the startup abort is responsible for stopping the machine.
		if (auto pException = fCheckAbort())
			co_return pException;

		_pEnvironment->f_SetStatus("VM running, setting up the agent", CAppManagerInterface::EStatusSeverity_Warning);

		// A guest agent that registers before provisioning keeps its running host name. A renamed host is reflected after setup and the next
		// guest agent start.
		if (!_pEnvironment->f_IsStarted())
		{
			// SSH installation requires saved provisioning with Remote Login enabled in its settings. Otherwise, wait for an agent already
			// installed in the guest to connect.
			if (!bCanBootstrap)
			{
				_pEnvironment->f_SetStatus("VM running, waiting for the agent installed in the guest", CAppManagerInterface::EStatusSeverity_Warning);

				auto ConnectedResult = co_await _pEnvironment->m_OnAgentConnected.f_Insert()
					.f_Future()
					.f_Timeout
					(
						600.0
						, "Timed out waiting for the agent installed in the VM guest to connect. The VM image carries no provisioning credentials with "
						"remote login to install one"
					)
					.f_Wrap()
				;

				if (!ConnectedResult && !_pEnvironment->f_IsStarted())
				{
					if (_pEnvironment->m_bStartAbortRequested)
						co_return ConnectedResult.f_GetException();

					CStr Error = "Cannot set up the agent for environment '{}': {}"_f << _pEnvironment->m_Name << ConnectedResult.f_GetExceptionStr();
					_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
					fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its start failed");
					co_return DMibErrorInstance(Error);
				}

				co_return {};
			}

			auto BootstrapResult = co_await fp_BootstrapVMAgentOverSSH(_pEnvironment, Provisioning, AgentExecutable, ConnectSettings).f_Wrap();

			if (!BootstrapResult && !_pEnvironment->f_IsStarted())
			{
				// The operation that requested the startup abort sets the status and stops the machine.
				if (_pEnvironment->m_bStartAbortRequested)
					co_return BootstrapResult.f_GetException();

				CStr Error = fg_Format("Failed to set up the environment agent through SSH: {}", BootstrapResult.f_GetExceptionStr());
				_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
				fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its start failed");
				co_return BootstrapResult.f_GetException();
			}

			if (!_pEnvironment->f_IsStarted())
			{
				if (_pEnvironment->m_bStartAbortRequested)
					co_return DMibErrorInstance("Environment '{}' is stopping"_f << _pEnvironment->m_Name);

				_pEnvironment->f_SetStatus("Agent installed, waiting for agent", CAppManagerInterface::EStatusSeverity_Warning);

				auto ConnectedResult = co_await _pEnvironment->m_OnAgentConnected.f_Insert()
					.f_Future()
					.f_Timeout(120.0, "Timed out waiting for the environment agent in the VM to connect")
					.f_Wrap()
				;

				if (!ConnectedResult && !_pEnvironment->f_IsStarted())
				{
					if (_pEnvironment->m_bStartAbortRequested)
						co_return ConnectedResult.f_GetException();

					CStr GuestLog = co_await fp_FetchVMAgentGuestLog(_pEnvironment, Provisioning);

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "The agent for environment '{}' did not connect; guest agent log:\n{}", _pEnvironment->m_Name, GuestLog);

					_pEnvironment->f_SetStatus(fg_Format("Agent failed to connect: {}", ConnectedResult.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);
					fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its start failed");
					co_return ConnectedResult.f_GetException();
				}
			}
		}

		co_return {};
	}

	namespace
	{
		struct CVMBootstrapOutputCaptureActor : public NProcess::CProcessLaunchActor
		{
			struct CState
			{
				NThread::CMutual m_Lock;
				CStr m_Output;
				bool m_bOutputLimitReached = false;
			};

			CVMBootstrapOutputCaptureActor(NStorage::TCSharedPointer<CState> const &_pState);

		protected:
			bool fp_WillFilterOutput() override;
			void fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output) override;

		private:
			NStorage::TCSharedPointer<CState> mp_pState;
		};

		CVMBootstrapOutputCaptureActor::CVMBootstrapOutputCaptureActor(NStorage::TCSharedPointer<CState> const &_pState)
			: mp_pState(_pState)
		{
		}

		bool CVMBootstrapOutputCaptureActor::fp_WillFilterOutput()
		{
			return true;
		}

		// Bound captured output because the guest controls it.
		constexpr umint gc_VMBootstrapMaxOutput = 256 * 1024;

		void CVMBootstrapOutputCaptureActor::fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output)
		{
			DMibLock(mp_pState->m_Lock);

			if (mp_pState->m_bOutputLimitReached)
			{
				o_Output.f_Clear();
				return;
			}

			umint nRemaining = gc_VMBootstrapMaxOutput - mp_pState->m_Output.f_GetLen();
			if (umint(o_Output.f_GetLen()) > nRemaining)
			{
				o_Output = o_Output.f_Left(nRemaining) + "\n[Further output omitted]\n";
				mp_pState->m_bOutputLimitReached = true;
			}

			mp_pState->m_Output += o_Output;
		}

		struct CVMBootstrapRunResult
		{
			uint32 m_ExitCode = 0;
			CStr m_Output;
		};

		// Install the daemon on the boot disk so it can start before its application storage mounts.
		constexpr ch8 const gc_VMAgentGuestDirectory[] = "/opt/Malterlib/Agent";
		constexpr ch8 const gc_VMAgentDaemonName[] = "MalterlibAppManagerAgent";

		// Stage root-run files in the SSH user's private directory so other guest accounts cannot replace them before sudo runs. Keep the path
		// quoted for expansion by the guest shell.
		constexpr ch8 const gc_VMBootstrapStageDirectory[] = "\"$HOME/.MalterlibAgentBootstrap\"";

		// The first SSH connection pins the guest key in the image bundle because bootstrap sends an administrator password and an agent ticket.
		// A stable alias keeps that pin across address changes. Offer only the provisioned password so unrelated client keys cannot exhaust the
		// guest's authentication attempts.
		TCVector<CStr> fg_CreateVMBootstrapSSHOptions(CStr const &_BundleDirectory)
		{
			return fg_CreateVector<CStr>
				(
					"-F"
					, "/dev/null"
					, "-o"
					, "PubkeyAuthentication=no"
					, "-o"
					, "IdentityAgent=none"
					, "-o"
					, "PreferredAuthentications=keyboard-interactive,password"
					, "-o"
					, "StrictHostKeyChecking=accept-new"
					// Quote option values containing whitespace because ssh otherwise splits them.
					, "-o"
					, "UserKnownHostsFile=\"{}\""_f << (_BundleDirectory / ".BootstrapKnownHosts")
					, "-o"
					, "HostKeyAlias=MalterlibEnvironmentGuest"
					, "-o"
					, "GlobalKnownHostsFile=/dev/null"
					, "-o"
					, "ConnectTimeout=10"
					, "-o"
					, "NumberOfPasswordPrompts=1"
					, "-o"
					, "ServerAliveInterval=15"
					, "-o"
					, "ServerAliveCountMax=4"
					, "-o"
					, "LogLevel=ERROR"
				)
			;
		}

		// Runs a guest command and sends input after process launch. Input sent before launch is discarded.
		auto fg_RunVMBootstrapSSH
			(
				TCActor<CActor> _CallbackActor
				, CStr _LogName
				, CStr _WorkingDirectory
				, bool _bLogToStdErr
				, CStr _AskPassPath
				, CStr _Password
				, CStr _Executable
				, TCVector<CStr> _Arguments
				, CStrIO _StdInData
				, fp64 _Timeout
				, TCFunction<bool ()> _fAborted
			)
			-> TCFuture<CVMBootstrapRunResult>
		{
			NStorage::TCSharedPointer<CVMBootstrapOutputCaptureActor::CState> pOutputState = fg_Construct();

			TCPromiseFuturePair<void> LaunchedPromise;
			TCPromiseFuturePair<uint32> ExitPromise;

			CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
				(
					fg_Move(_Executable)
					, _Arguments
					, _WorkingDirectory
					, [Launched = LaunchedPromise.m_Promise, Exited = ExitPromise.m_Promise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
					{
						switch (_State.f_GetTypeID())
						{
						case NProcess::EProcessLaunchState_Launched:
							if (!Launched.f_IsSet())
								Launched.f_SetResult();
							break;
						case NProcess::EProcessLaunchState_LaunchFailed:
							{
								auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();

								auto pException = DMibErrorInstance("Failed to launch SSH: {}"_f << LaunchError).f_ExceptionPointer();
								if (!Launched.f_IsSet())
									Launched.f_SetException(pException);
								if (!Exited.f_IsSet())
									Exited.f_SetException(pException);
							}
							break;
						case NProcess::EProcessLaunchState_Exited:
							{
								uint32 ExitCode = _State.f_Get<NProcess::EProcessLaunchState_Exited>();

								if (!Launched.f_IsSet())
									Launched.f_SetResult();
								if (!Exited.f_IsSet())
									Exited.f_SetResult(ExitCode);
							}
							break;
						}
					}
				)
			;

			auto &LaunchParams = Launch.m_Params;
			LaunchParams.m_Environment["SSH_ASKPASS"] = _AskPassPath;
			LaunchParams.m_Environment["SSH_ASKPASS_REQUIRE"] = "force";
			LaunchParams.m_Environment["DISPLAY"] = ":0";
			LaunchParams.m_Environment["MALTERLIB_VM_SSH_PASSWORD"] = _Password;
			LaunchParams.m_bMergeEnvironment = true;

			Launch.m_LogName = fg_Move(_LogName);
			Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
			// An unterminated guest line could grow without limit before the output limit sees it.
			Launch.m_bWholeLineOutput = false;
			if (_bLogToStdErr)
				Launch.m_ToLog |= CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;

			TCActor<NProcess::CProcessLaunchActor> LaunchActor = fg_ConstructActor<CVMBootstrapOutputCaptureActor>(pOutputState);

			auto LaunchSubscription = co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_Launch, Launch, _CallbackActor).f_Wrap();
			if (!LaunchSubscription)
			{
				co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the agent setup launch");

				co_return LaunchSubscription.f_GetException();
			}

			auto LaunchedResult = co_await fg_Move(LaunchedPromise.m_Future).f_Timeout(30.0, "Timed out waiting for SSH to launch").f_Wrap();

			if (LaunchedResult)
			{
				co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_SendStdIn, fg_Move(_StdInData)).f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to send the agent setup input")
				;
				co_await fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_CloseStdIn).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to close the agent setup input");
			}

			// The exit callback runs on _CallbackActor, which also runs this coroutine. A stop can end the wait before the command timeout.
			bool bAborted = false;
			bool bTimedOut = false;
			if (LaunchedResult)
			{
				auto ExitedCheck = ExitPromise.m_Promise;
				NTime::CStopwatch Stopwatch{true};
				while (!ExitedCheck.f_IsSet())
				{
					if (_fAborted())
					{
						bAborted = true;
						break;
					}

					if (Stopwatch.f_GetTime() >= _Timeout)
					{
						bTimedOut = true;
						break;
					}

					co_await fg_Timeout(0.5);
				}
			}

			TCAsyncResult<uint32> ExitResult;
			if (bAborted)
				ExitResult.f_SetException(DMibErrorInstance("Environment is stopping"));
			else if (bTimedOut)
				ExitResult.f_SetException(DMibErrorInstance("The SSH agent setup attempt timed out"));
			else if (LaunchedResult)
				ExitResult = co_await fg_Move(ExitPromise.m_Future).f_Wrap();

			co_await fg_Move(LaunchActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the agent setup launch");

			if (!LaunchedResult)
				co_return LaunchedResult.f_GetException();

			if (!ExitResult)
				co_return ExitResult.f_GetException();

			CVMBootstrapRunResult Result;
			Result.m_ExitCode = *ExitResult;

			{
				DMibLock(pOutputState->m_Lock);
				Result.m_Output = fg_Move(pOutputState->m_Output);
			}

			co_return Result;
		}
	}

	// The helper runs with AppManager privileges, so keep it outside storage writable by application accounts.
	CStr CAppManagerActor::fp_GetVMBootstrapAskPassPath(CEnvironment const &_Environment)
	{
		return mp_State.m_RootDirectory / "VMBootstrap" / ("{}.AskPass.sh"_f << _Environment.m_Name);
	}

	auto CAppManagerActor::fp_BootstrapVMAgentOverSSH
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, NVirtualization::CMacOSGuestProvisioning _Provisioning
			, CStr _AgentExecutable
			, CStr _ConnectSettings
		)
		-> TCFuture<void>
	{
		// The isolated network reserves a fixed guest address.
		CStr GuestIP = co_await _pEnvironment->m_VMActor(&NVirtualization::CVirtualMachineActor::f_GetGuestAddress);
		if (GuestIP.f_IsEmpty())
			co_return DMibErrorInstance("The virtual machine has no guest address");

		// The askpass helper supplies the password without a terminal prompt.
		CStr AskPassPath = fp_GetVMBootstrapAskPassPath(*_pEnvironment);
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [AskPassPath]()
					{
						CFile::fs_CreateDirectory(CFile::fs_GetPath(AskPassPath));
						CFile::fs_WriteStringToFile
							(
								AskPassPath
								, "#!/bin/sh\n"
								"printf '%s\\n' \"$MALTERLIB_VM_SSH_PASSWORD\"\n"
								, false
								, EFileAttrib_Executable
							)
						;
					}
					% "Failed to write the SSH ask pass helper"
				)
			;
		}

		CStr AgentDirectory = CFile::fs_GetPath(_AgentExecutable);
		CStr ExecutableName = CFile::fs_GetFile(_AgentExecutable);

		TCVector<CStr> AgentFiles;
		{
			TCVector<CStr> Candidates = fg_CreateVector<CStr>(ExecutableName, "MalterlibHelper", CFile::fs_GetFileNoExt(ExecutableName) + "VersionInfo.json", "AppManagerSettings.json");

			auto BlockingActorCheckout = fg_BlockingActor();

			AgentFiles = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AgentDirectory, Candidates = fg_Move(Candidates)]()
					{
						TCVector<CStr> Files;
						for (auto &Candidate : Candidates)
						{
							if (CFile::fs_FileExists(AgentDirectory / Candidate))
								Files.f_Insert(fg_TempCopy(Candidate));
						}

						return Files;
					}
				)
			;
		}

		CStr QuotedExecutableName = NStr::fg_StrEscapeBashSingleQuotes(ExecutableName);

		CStr AgentFileList;
		for (auto &File : AgentFiles)
		{
			if (!AgentFileList.f_IsEmpty())
				AgentFileList += " ";
			AgentFileList += NStr::fg_StrEscapeBashSingleQuotes(File);
		}

		// Address and launch ID changes require an agent restart. During SSH bootstrap, refresh the ticket for the agent's next request even
		// when keeping the running daemon. A refreshed host name takes effect at the next agent startup, including when the agent registered
		// while bootstrap was still running.
		CStr ConnectIdentity;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the agent connect settings");

			CEJsonSorted ConnectJson = CEJsonSorted::fs_FromString(_ConnectSettings);
			CStr IdentityData = ConnectJson["Address"].f_String() + "\n" + ConnectJson["LaunchID"].f_String();
			ConnectIdentity = NCryptography::CHash_SHA256::fs_DigestFromData(IdentityData.f_GetStr(), IdentityData.f_GetLen()).f_GetString();
		}

		// If the files and connection identity match and launchd still has the service loaded, refresh the connect file without reinstalling the
		// service.
		CStr BootstrapScript = fg_Format
			(
				"set -e\n"
				"StageDir=\"$1\"\n"
				"(umask 077; cat > \"$StageDir/AgentConnect.json\") <<'MalterlibConnectEnd'\n"
				"{}\n"
				"MalterlibConnectEnd\n"
				"AgentDir='{}'\n"
				"NewDir=\"$AgentDir.bootstrap\"\n"
				"rm -rf \"$NewDir\"\n"
				"mkdir -p \"$NewDir\"\n"
				"tar -xf \"$StageDir/AgentFiles.tar\" -C \"$NewDir\"\n"
				"rm -f \"$StageDir/AgentFiles.tar\"\n"
				"MalterlibSame=1\n"
				"for MalterlibFile in {}; do\n"
				"	if ! cmp -s \"$NewDir/$MalterlibFile\" \"$AgentDir/$MalterlibFile\"; then\n"
				"		MalterlibSame=0\n"
				"	fi\n"
				"done\n"
				"if [ \"$(cat \"$AgentDir/AppManagerAgentConnectIdentity\" 2>/dev/null || true)\" != '{}' ]; then\n"
				"	MalterlibSame=0\n"
				"fi\n"
				"if [ \"$MalterlibSame\" = \"1\" ] && launchctl print 'system/{}' >/dev/null 2>&1; then\n"
				"	rm -rf \"$NewDir\"\n"
				"	umask 077\n"
				"	cp \"$StageDir/AgentConnect.json\" \"$AgentDir/AppManagerAgentConnect.json\"\n"
				"	echo MalterlibAgentKept\n"
				"	exit 0\n"
				"fi\n"
				"if [ -x \"$AgentDir/\"{} ]; then\n"
				"	\"$AgentDir/\"{} --daemon-stop --mode global '{}' >/dev/null 2>&1 || true\n"
				"fi\n"
				"mkdir -p \"$AgentDir\"\n"
				"for MalterlibFile in {}; do\n"
				"	mv -f \"$NewDir/$MalterlibFile\" \"$AgentDir/$MalterlibFile\"\n"
				"done\n"
				"rm -rf \"$NewDir\"\n"
				"umask 077\n"
				"cp \"$StageDir/AgentConnect.json\" \"$AgentDir/AppManagerAgentConnect.json\"\n"
				"printf '%s' '{}' > \"$AgentDir/AppManagerAgentConnectIdentity\"\n"
				"cd \"$AgentDir\"\n"
				"./{} --daemon-add --mode global --run-as-user root --run-as-group wheel --no-fail-if-added '{}'\n"
				, _ConnectSettings
				, gc_VMAgentGuestDirectory
				, AgentFileList
				, ConnectIdentity
				, "{}.{}"_f << NDaemon::CDaemon::fs_GetUniquePrefix() << gc_VMAgentDaemonName
				, QuotedExecutableName
				, QuotedExecutableName
				, gc_VMAgentDaemonName
				, AgentFileList
				, ConnectIdentity
				, QuotedExecutableName
				, gc_VMAgentDaemonName
			)
		;

		DMibLogWithCategory
			(
				Malterlib/Cloud/AppManager
				, Info
				, "Setting up the agent for environment '{}' through SSH as user '{}' at {}"
				, _pEnvironment->m_Name
				, _Provisioning.m_Username
				, GuestIP
			)
		;

		auto fAborted = [this, _pEnvironment]
			{
				return _pEnvironment->m_bDeleted || _pEnvironment->m_bRemoving || _pEnvironment->m_bStopping || _pEnvironment->m_bStartAbortRequested || mp_bStoppingApp;
			}
		;

		// First-boot provisioning can delay SSH availability.
		CStr LastError = "The guest did not accept SSH connections";
		for (umint Attempt = 0; Attempt < 90; ++Attempt)
		{
			if (Attempt)
				co_await fg_Timeout(5.0);

			if (_pEnvironment->f_IsStarted())
				co_return {};

			if (fAborted())
				co_return DMibErrorInstance("Environment is stopping");

			CStr LogName = "Environment/{}/AgentBootstrap"_f << _pEnvironment->m_Name;

			// The account and address argument follows -- so ssh cannot interpret it as an option.
			CStr Target = fg_Format("{}@{}", _Provisioning.m_Username, GuestIP);

			TCVector<CStr> CommonOptions = fg_CreateVMBootstrapSSHOptions(fp_GetEnvironmentVMBundleDirectory(*_pEnvironment));

			// The bootstrap script carries the connection ticket and must stay in the SSH user's private directory.
			CStr Error;
			{
				CStr Pipeline = "tar -cf - -C {}"_f << NStr::fg_StrEscapeBashSingleQuotes(AgentDirectory);
				for (auto &File : AgentFiles)
					Pipeline += " " + NStr::fg_StrEscapeBashSingleQuotes(File);

				Pipeline += " | exec /usr/bin/ssh";
				for (auto &Option : CommonOptions)
					Pipeline += " " + NStr::fg_StrEscapeBashSingleQuotes(Option);
				Pipeline += " -- " + NStr::fg_StrEscapeBashSingleQuotes(Target);
				Pipeline += " " + NStr::fg_StrEscapeBashSingleQuotes(CStr("umask 077 && rm -rf {0} && mkdir {0} && cat > {0}/AgentFiles.tar"_f << gc_VMBootstrapStageDirectory));

				auto TransferResult = co_await fg_RunVMBootstrapSSH
					(
						fg_ThisActor(this)
						, LogName
						, mp_State.m_RootDirectory
						, mp_bLogLaunchesToStdErr
						, AskPassPath
						, _Provisioning.m_Password
						, "/bin/sh"
						, fg_CreateVector<CStr>("-c", fg_Move(Pipeline))
						, CStrIO()
						, 300.0
						, fAborted
					)
					.f_Wrap()
				;

				if (!TransferResult)
					Error = TransferResult.f_GetExceptionStr();
				else if (TransferResult->m_ExitCode != 0)
					Error = fg_Format("Transferring the agent files failed with status {}: {}", TransferResult->m_ExitCode, CStr(TransferResult->m_Output.f_Trim()));
			}

			if (Error.f_IsEmpty())
			{
				TCVector<CStr> Arguments = CommonOptions;
				Arguments.f_Insert("--");
				Arguments.f_Insert(Target);
				Arguments.f_Insert(fg_Format("cat > {}/Bootstrap.sh", gc_VMBootstrapStageDirectory));

				CStrIO ScriptInput;
				ScriptInput += BootstrapScript;

				auto StageResult = co_await fg_RunVMBootstrapSSH
					(
						fg_ThisActor(this)
						, LogName
						, mp_State.m_RootDirectory
						, mp_bLogLaunchesToStdErr
						, AskPassPath
						, _Provisioning.m_Password
						, "/usr/bin/ssh"
						, fg_Move(Arguments)
						, fg_Move(ScriptInput)
						, 60.0
						, fAborted
					)
					.f_Wrap()
				;

				if (!StageResult)
					Error = StageResult.f_GetExceptionStr();
				else if (StageResult->m_ExitCode != 0)
					Error = fg_Format("Staging the setup script failed with status {}: {}", StageResult->m_ExitCode, CStr(StageResult->m_Output.f_Trim()));
			}

			if (Error.f_IsEmpty())
			{
				TCVector<CStr> Arguments = CommonOptions;
				Arguments.f_Insert("--");
				Arguments.f_Insert(Target);
				Arguments.f_Insert(fg_Format("sudo -S -p '' /bin/sh {0}/Bootstrap.sh {0}; MalterlibStatus=$?; rm -rf {0}; exit $MalterlibStatus", gc_VMBootstrapStageDirectory));

				// sudo only reads input when it needs a password. Put the connection settings in the staged script so they arrive regardless.
				CStrIO PasswordInput;
				PasswordInput += _Provisioning.m_Password;
				PasswordInput += "\n";

				auto RunResult = co_await fg_RunVMBootstrapSSH
					(
						fg_ThisActor(this)
						, LogName
						, mp_State.m_RootDirectory
						, mp_bLogLaunchesToStdErr
						, AskPassPath
						, _Provisioning.m_Password
						, "/usr/bin/ssh"
						, fg_Move(Arguments)
						, fg_Move(PasswordInput)
						, 180.0
						, fAborted
					)
					.f_Wrap()
				;

				if (!RunResult)
					Error = RunResult.f_GetExceptionStr();
				else if (RunResult->m_ExitCode != 0)
					Error = fg_Format("SSH exited with status {}: {}", RunResult->m_ExitCode, CStr(RunResult->m_Output.f_Trim()));
				else
				{
					if (_pEnvironment->m_VMAgentLaunchID != _pEnvironment->m_LaunchID || _pEnvironment->m_VMAgentFingerprint != _pEnvironment->m_VMAgentDesiredFingerprint)
					{
						_pEnvironment->m_VMAgentLaunchID = _pEnvironment->m_LaunchID;
						_pEnvironment->m_VMAgentFingerprint = _pEnvironment->m_VMAgentDesiredFingerprint;

						co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to persist the environment agent launch id");
					}

					bool bKept = RunResult->m_Output.f_Find("MalterlibAgentKept") >= 0;

					DMibLogWithCategory
						(
							Malterlib/Cloud/AppManager
							, Info
							, "{} the agent for environment '{}' in the guest at {}"
							, bKept ? "Kept" : "Installed"
							, _pEnvironment->m_Name
							, GuestIP
						)
					;

					co_return {};
				}
			}

			if (Error != LastError)
			{
				LastError = Error;

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Agent setup attempt for environment '{}' failed, retrying: {}", _pEnvironment->m_Name, Error);

				CStr StatusError = Error;
				if (auto iNewLine = StatusError.f_FindChar('\n'); iNewLine >= 0)
					StatusError = StatusError.f_Left(iNewLine);
				StatusError = StatusError.f_Left(160);

				_pEnvironment->f_SetStatus("Setting up the environment agent through SSH: {}"_f << StatusError, CAppManagerInterface::EStatusSeverity_Warning);
			}
		}

		co_return DMibErrorInstance("Failed to set up the agent in the guest: {}"_f << LastError);
	}

	TCFuture<CStr> CAppManagerActor::fp_FetchVMAgentGuestLog(TCSharedPointer<CEnvironment> _pEnvironment, NVirtualization::CMacOSGuestProvisioning _Provisioning)
	{
		if (!_pEnvironment->m_VMActor)
			co_return CStr("The virtual machine is not running");

		auto GuestIPResult = co_await _pEnvironment->m_VMActor(&NVirtualization::CVirtualMachineActor::f_GetGuestAddress).f_Wrap();
		if (!GuestIPResult)
			co_return CStr(fg_Format("Failed to get the guest address: {}", GuestIPResult.f_GetExceptionStr()));

		CStr GuestIP = fg_Move(*GuestIPResult);
		if (GuestIP.f_IsEmpty())
			co_return CStr("The virtual machine has no guest address");

		TCVector<CStr> Arguments = fg_CreateVMBootstrapSSHOptions(fp_GetEnvironmentVMBundleDirectory(*_pEnvironment));
		Arguments.f_Insert("--");
		Arguments.f_Insert(fg_Format("{}@{}", _Provisioning.m_Username, GuestIP));
		// Read the guest agent log with sudo because it is readable only by root.
		for (auto pWord : {"sudo", "-S", "-p", "''", "tail", "-n", "60"})
			Arguments.f_Insert(pWord);
		Arguments.f_Insert(fg_Format("{}/Log/AppManager.log", gc_VMAgentGuestDirectory));
		Arguments.f_Insert("2>&1");

		CStrIO PasswordInput;
		PasswordInput += _Provisioning.m_Password;
		PasswordInput += "\n";

		auto Result = co_await fg_RunVMBootstrapSSH
			(
				fg_ThisActor(this)
				, "Environment/{}/AgentGuestLog"_f << _pEnvironment->m_Name
				, mp_State.m_RootDirectory
				, false
				, fp_GetVMBootstrapAskPassPath(*_pEnvironment)
				, _Provisioning.m_Password
				, "/usr/bin/ssh"
				, fg_Move(Arguments)
				, fg_Move(PasswordInput)
				, 30.0
				, []
				{
					return false;
				}
			)
			.f_Wrap()
		;

		if (!Result)
			co_return CStr(fg_Format("Failed to fetch the guest agent log: {}", Result.f_GetExceptionStr()));

		co_return fg_Move(Result->m_Output);
	}

#ifdef DPlatformFamily_macOS
	TCFuture<void> CAppManagerActor::fp_EndEnvironmentWindowSession(TCSharedPointer<CEnvironment> _pEnvironment, bool _bWasStarted, bool _bWindowVMMayHaveRun)
	{
		_pEnvironment->m_bWindowOpen = false;

		// The VM of the window ends with the window session, but the disconnect of its agent can arrive after the reply. Retire the agent here so
		// the environment doesn't count as started, and change the assign sequence so the late disconnect doesn't reach a restarted VM. The window
		// runs in the command-line process, so a session that ends because that connection was lost is taken as the end of its VM too. A session
		// that ends before it asked the client for the window, or whose client reports that the VM of the window didn't start, has no VM of its
		// own, so a connected agent belongs to a VM it didn't take over.
		if (_bWindowVMMayHaveRun && !_pEnvironment->m_VMActor && _pEnvironment->m_AgentInterface)
		{
			++_pEnvironment->m_AgentInterfaceAssignSequence;
			fp_OnEnvironmentAgentDisconnected(_pEnvironment);
		}

		bool bRestart = _bWasStarted || _pEnvironment->m_bRestartAfterWindow;
		_pEnvironment->m_bRestartAfterWindow = false;

		if (!bRestart || _pEnvironment->m_bStoppedManually)
		{
			if (!_pEnvironment->f_IsStarted() && !_pEnvironment->m_bStarting)
				_pEnvironment->f_SetStatus("Not started", CAppManagerInterface::EStatusSeverity_Warning);

			// Automatic updates reschedule while the window has no agent, and no dependency pass ends a session that doesn't restart the
			// environment
			if (mp_bPendingAutoUpdate && !mp_bStoppingApp)
				fp_AutoUpdate_Update();

			co_return {};
		}

		co_await fp_EnsureEnvironmentStarted(_pEnvironment);
		fp_UpdateApplicationDependencies();

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnvironmentWindow(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		using namespace NVirtualization;

		CStr Name = _Params["Name"].f_String();

		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentWindow"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", Name)}.f_Description("Access environment {} in AppManager"_f << Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Open environment window in AppManager", Permissions, CallingHostInfo) % "Permission denied opening environment window" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment window, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment window, environment name)", Permissions["Environment"]);

		// Refuse a client that cannot host the window before stopping the environment because the client takes over the VM.
		if (!_pCommandLine->f_SupportsRequest())
		{
			co_await _pCommandLine->f_StdErr
				(
					"The VM window needs a command line client with protocol version 0x{nh} or later; update the client\n"_f << uint32(ICCommandLineControl::EProtocolVersion_SupportRequest)
				)
			;
			co_return 1;
		}

		auto *pFindEnvironment = mp_Environments.f_FindEqual(Name);
		if (!pFindEnvironment)
		{
			co_await _pCommandLine->f_StdErr("No such environment '{}'\n"_f << Name);
			co_return 1;
		}

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' is not a VM environment\n"_f << Name);
			co_return 1;
		}

		CStr BundleDirectory = fp_BuildEnvironmentVMConfig(*pEnvironment).m_BundleDirectory;

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (!bBundleExists)
		{
			co_await _pCommandLine->f_StdErr("VM image bundle '{}' does not exist\n"_f << BundleDirectory);
			co_return 1;
		}

		if (mp_CreatingVMImageBundles.f_FindEqual(BundleDirectory.f_LowerCase()))
		{
			co_await _pCommandLine->f_StdErr("VM image bundle '{}' is being created\n"_f << BundleDirectory);
			co_return 1;
		}

		// Recheck after validating the bundle because the environment can be removed or its image changed. Reserve the bundle before suspending
		// again.
		if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || fp_BuildEnvironmentVMConfig(*pEnvironment).m_BundleDirectory != BundleDirectory)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' was removed or changed its VM image while the window opened\n"_f << Name);
			co_return 1;
		}

		if (pEnvironment->m_bWindowOpen)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' is already open in a window\n"_f << Name);
			co_return 1;
		}

		// The window boots the VM itself, so it refuses the data that a removal partly deleted as a start does.
		if (pEnvironment->m_bDataRemovalStarted)
		{
			co_await _pCommandLine->f_StdErr("A removal of environment '{}' deleted part of its data. Remove it again with --delete-application-data.\n"_f << Name);
			co_return 1;
		}

		// Include an environment that is already stopping because its existing host can still hold the VM bundle when the window opens.
		bool bWasStarted = pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping || pEnvironment->m_VMActor;

		// A settings batch that stopped the environment skips restarting it while the window is open.
		bool bRestartOnClose = bWasStarted || pEnvironment->m_bSettingsRestartPending;

		// Reserve the image before the stop suspends so no other start can boot a second VM from it.
		pEnvironment->m_bWindowOpen = true;
		bool bWindowRequested = false;

		// Release the image even on failure. Restore an environment that was active unless it has been stopped manually.
		auto EndWindowSession = co_await fg_AsyncDestroy
			(
				[this, pEnvironment, bRestartOnClose, &bWindowRequested]() -> TCFuture<void>
				{
					auto pLocalEnvironment = pEnvironment;
					bool bLocalWindowRequested = bWindowRequested;

					auto Result = co_await fp_EndEnvironmentWindowSession(pLocalEnvironment, bRestartOnClose, bLocalWindowRequested).f_Wrap();
					if (!Result)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Error
								, "Failed to start environment '{}' after the window session: {}"
								, pLocalEnvironment->m_Name
								, Result.f_GetExceptionStr()
							)
						;
					}

					co_return {};
				}
			)
		;

		// The command-line window hosts its own VM, so release the image bundle from the existing host first.
		if (bWasStarted)
		{
			// A client that disconnects here ends the session before the stop, so new VM settings apply at the next start, which the operator controls.
			co_await _pCommandLine->f_StdOut("Stopping environment '{}'\n"_f << Name);

			// Both idle waits share one guest deadline, which closes the file applies from that time also between the waits and during the stop.
			fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
			TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
			pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
			co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure);

			// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through
			// the actor queue, where an update can be admitted first, so wait again with admission closed. The window session admits updates.
			++pEnvironment->m_nUpdateAdmissionClosed;
			auto ReopenUpdateAdmission = g_OnScopeExit / [pEnvironment]
				{
					--pEnvironment->m_nUpdateAdmissionClosed;
				}
			;

			co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure);
			auto StopResult = co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap();
			if (!StopResult)
				co_return _pCommandLine->f_AddAsyncResult(StopResult);
		}

		// Preserve the guest launch ID so an installed agent can reconnect in the window session.
		co_await (fp_EnsureEnvironmentListen(pEnvironment) % "Failed to add environment listen");

		pEnvironment->f_SetStatus("Environment window open", CAppManagerInterface::EStatusSeverity_Warning);

		// Other VM settings can change while the environment is stopping.
		CVirtualMachineConfig Config = fp_BuildEnvironmentVMConfig(*pEnvironment);
		Config.m_Provisioning = co_await fp_LoadVMImageProvisioning(Config.m_BundleDirectory);

		CEJsonSorted WindowConfig = fg_AppManager_BuildVMWindowConfig(Config, pEnvironment->m_Settings.m_VMBackend, fg_Format("AppManager Environment '{}'", Name));

		co_await _pCommandLine->f_StdOut
			(
				"Opening a window for environment '{}'\n"
				"Closing the window asks the guest to shut down; closing it again forces the stop\n"_f
				<< Name
			)
		;

		bWindowRequested = true;
		auto WindowResult = co_await _pCommandLine->f_Request(fg_Move(WindowConfig)).f_Wrap();

		// A client that reports that the VM of the window didn't start leaves the agent of a VM that survived an AppManager restart, which can
		// connect while the window opens and hold the image. Without a reply the connection to the client was lost, which ends the VM it hosted.
		bool bWindowVMStarted = true;
		CStr WindowError;
		if (WindowResult && WindowResult->f_IsObject())
		{
			if (auto *pStarted = WindowResult->f_GetMember("Started", EJsonType_Boolean))
				bWindowVMStarted = pStarted->f_Boolean();

			if (auto *pError = WindowResult->f_GetMember("Error", EJsonType_String))
				WindowError = pError->f_String();
		}

		// The result holds the reply, which an exception can only replace in a cleared result.
		if (!WindowError.f_IsEmpty())
		{
			WindowResult.f_Clear();
			WindowResult.f_SetException(DMibErrorInstance(WindowError).f_ExceptionPointer());
		}

		EndWindowSession.f_Clear();

		auto EndResult = co_await fp_EndEnvironmentWindowSession(pEnvironment, bRestartOnClose, bWindowVMStarted).f_Wrap();
		if (!EndResult)
		{
			if (WindowResult)
				co_return _pCommandLine->f_AddAsyncResult(EndResult);

			co_await _pCommandLine->f_StdErr("Failed to start environment '{}' after the window session: {}\n"_f << Name << EndResult.f_GetExceptionStr());
		}

		co_return _pCommandLine->f_AddAsyncResult(WindowResult);
	}
#endif

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_CreateVMImage(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		using namespace NVirtualization;

		CStr Name = _Params["Name"].f_String();
		CStr RestoreImage = _Params["RestoreImage"].f_String();

		// The image name becomes a storage directory.
		if (!CVersionManager::fs_IsValidApplicationName(Name))
		{
			co_await _pCommandLine->f_StdErr("'{}' is not a valid VM image name\n"_f << Name);
			co_return 1;
		}

		if (CStr ProvisionUsername = _Params["ProvisionUsername"].f_AsString(); !ProvisionUsername.f_IsEmpty() && !fg_AppManager_IsValidVMProvisionUsername(ProvisionUsername))
		{
			co_await _pCommandLine->f_StdErr("'{}' is not a valid account name for the guest\n"_f << ProvisionUsername);
			co_return 1;
		}

		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/VMImageCreate"}};

		CStr ParentApplication = _Params["ParentApplication"].f_String();
		if (!ParentApplication.f_IsEmpty())
		{
			Permissions["ParentApplication"] =
				{
					CPermissionQuery{"AppManager/AppAll", "AppManager/App/{}"_f << ParentApplication}.f_Description("Access application {} in AppManager"_f << ParentApplication)
				}
			;
		}

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Create VM image in AppManager", Permissions, CallingHostInfo) % "Permission denied creating VM image" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(VM image create, command)", Permissions["Command"]);

		if (auto *pHasPermission = HasPermissions.f_FindEqual("ParentApplication"); pHasPermission && !*pHasPermission)
			co_return Auditor.f_AccessDenied("(VM image create, parent application)", Permissions["ParentApplication"]);

		if (!fg_IsVirtualizationBackendAvailable(EVirtualizationBackend_Default))
		{
			co_await _pCommandLine->f_StdErr("No virtualization backend is available on this host\n");
			co_return 1;
		}

		CStr BaseDirectory = mp_State.m_RootDirectory;

		if (!ParentApplication.f_IsEmpty())
		{
			auto *pFindApplication = mp_Applications.f_FindEqual(ParentApplication);
			if (!pFindApplication)
			{
				co_await _pCommandLine->f_StdErr("Parent application '{}' does not exist\n"_f << ParentApplication);
				co_return 1;
			}

			if ((*pFindApplication)->f_NeedsEncryption() && !(*pFindApplication)->f_EncryptionOpened())
			{
				co_await _pCommandLine->f_StdErr("Parent application '{}' encryption is not yet opened\n"_f << ParentApplication);
				co_return 1;
			}

			// The backend needs a host-side image bundle, which an application in environment-managed storage cannot provide.
			if (fp_ApplicationRemoteStorageEnvironment(**pFindApplication))
			{
				co_await _pCommandLine->f_StdErr("Parent application '{}' keeps its files in environment-managed storage\n"_f << ParentApplication);
				co_return 1;
			}

			BaseDirectory = (*pFindApplication)->f_GetDirectory();
		}

		CStr BundleDirectory = fg_Format("{}/{}/{}", BaseDirectory, mcp_pVMImagesDirectory, Name);

		// Finish creating the image and saving provisioning before any dependent environment boots it. Provisioning only applies on first boot.
		CStr BundleReservation = BundleDirectory.f_LowerCase();
		if (mp_CreatingVMImageBundles.f_FindEqual(BundleReservation))
		{
			co_await _pCommandLine->f_StdErr("The VM image '{}' is being created\n"_f << Name);
			co_return 1;
		}

		mp_CreatingVMImageBundles[BundleReservation];
		auto EndReservation = g_OnScopeExit / [this, BundleReservation]
			{
				mp_CreatingVMImageBundles.f_Remove(BundleReservation);
			}
		;

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (bBundleExists)
		{
			co_await _pCommandLine->f_StdErr("The VM image '{}' already exists\n"_f << Name);
			co_return 1;
		}

		CMacOSVMImageCreateParams CreateParams;
		CreateParams.m_BundleDirectory = BundleDirectory;
		CreateParams.m_RestoreImagePath = RestoreImage;
		CreateParams.m_CPUCount = (uint32)_Params["VMCPUCount"].f_AsInteger();
		CreateParams.m_MemoryMB = (uint64)_Params["VMMemoryMB"].f_AsInteger();
		CreateParams.m_DiskSizeGB = (uint64)_Params["DiskSizeGB"].f_AsInteger();

		co_await _pCommandLine->f_StdOut("Creating VM image '{}' and installing macOS from {}\n"_f << Name << RestoreImage);

		NStorage::TCSharedPointer<NAtomic::TCAtomic<fp64>> pProgress = fg_Construct(0.0);
		NStorage::TCSharedPointer<NAtomic::TCAtomic<bool>> pDone = fg_Construct(false);

		TCPromiseFuturePair<void> DonePromise;
		{
			auto Promise = DonePromise.m_Promise;
			fg_CreateMacOSVMImage
				(
					fg_Move(CreateParams)
					, [pProgress](fp64 _Progress)
					{
						*pProgress = _Progress;
					}
				)
				> [Promise, pDone](TCAsyncResult<void> &&_Result) mutable
				{
					*pDone = true;
					if (!_Result)
						Promise.f_SetException(_Result.f_GetException());
					else
						Promise.f_SetResult();
				}
			;
		}

		// Installation continues after client disconnection. Store provisioning even if progress cannot be reported.
		fp64 LastReportedProgress = -1.0;
		bool bReportProgress = true;
		while (!*pDone)
		{
			co_await fg_Timeout(2.0);

			fp64 Progress = *pProgress;
			if (bReportProgress && Progress > LastReportedProgress)
			{
				LastReportedProgress = Progress;
				auto OutputResult = co_await _pCommandLine->f_StdOut("Installing: {}%\n"_f << aint((Progress * 100.0).f_Get())).f_Wrap();
				if (!OutputResult)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Stopped reporting the install progress of VM image '{}': {}", Name, OutputResult.f_GetExceptionStr());
					bReportProgress = false;
				}
			}
		}

		auto Result = co_await fg_Move(DonePromise.m_Future).f_Wrap();

		// Store provisioning with the image so it is available to whichever process boots it first.
		CStr ProvisionUsername = _Params["ProvisionUsername"].f_AsString();
		if (Result && !ProvisionUsername.f_IsEmpty())
		{
			CStr ProvisionPassword = _Params["ProvisionPassword"].f_AsString();
			if (ProvisionPassword.f_IsEmpty())
				ProvisionPassword = NCryptography::fg_RandomID(20);

			CEJsonSorted Provisioning;
			Provisioning["Username"] = ProvisionUsername;
			Provisioning["Password"] = ProvisionPassword;
			Provisioning["FullName"] = _Params["ProvisionFullName"].f_AsString();
			Provisioning["AutoLogin"] = _Params["ProvisionAutoLogin"].f_AsBoolean(true);
			Provisioning["EnableRemoteLogin"] = _Params["ProvisionEnableSSH"].f_AsBoolean(true);

			auto BlockingActorCheckout = fg_BlockingActor();

			CStr ProvisioningPath = fg_Format("{}/Provisioning.json", BundleDirectory);
			CStr Contents = Provisioning.f_ToString();
			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [ProvisioningPath, Contents]()
					{
						// The provisioning settings contain the guest administrator password.
						CFile::fs_WriteStringToFile(ProvisioningPath, Contents, true, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid);
					}
					% "Failed to write image provisioning"
				)
			;

			co_await _pCommandLine->f_StdOut
				(
					"Stored guest provisioning for user '{}' with password '{}'\n"
					"It is applied on the first boot of the image, which also sets up the environment agent through SSH\n"_f
					<< ProvisionUsername
					<< ProvisionPassword
				)
			;
		}

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}
}
