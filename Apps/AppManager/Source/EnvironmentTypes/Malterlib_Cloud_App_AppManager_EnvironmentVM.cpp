// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVM.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMWindowHost.h"

namespace NMib::NCloud::NAppManager
{
	using namespace NVirtualization;

	CVMEnvironmentActor::CVMEnvironmentActor(CEnvironmentActorOptions &&_Options)
		: CEnvironmentActor(fg_Move(_Options))
		, mp_AgentInstaller(mp_Options)
	{
	}

	TCFuture<CPreparedEnvironment> CVMEnvironmentActor::f_Prepare(CEnvironmentAgentParams _Agent)
	{
		auto CheckAborted = co_await fg_OnResume
			(
				[this]() -> CExceptionPointer
				{
					return fp_CheckStartAborted();
				}
			)
		;

		co_await fp_CheckHost();

		fp_SetStatus("Starting VM");

		mp_AgentExecutable = _Agent.m_Executable;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			mp_AgentFingerprint = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AgentExecutable = mp_AgentExecutable]()
					{
						return CVMAgentInstaller::fs_GetFingerprint(AgentExecutable);
					}
				)
			;
		}

		// The agent keeps the socket path of its installation
		mp_AgentFingerprint += "Socket:{}\n"_f << mp_Options.m_Config.m_AgentSocketPath;

		mp_Provisioning = co_await fg_LoadVMImageProvisioning(mp_Options.m_Config.m_VMBundleDirectory);

		// Without remote-login provisioning, startup needs a guest agent already installed for this environment.
		if (!fp_CanInstallAgent() && mp_State.m_VMAgentLaunchID.f_IsEmpty())
		{
			co_return DMibErrorInstance
				(
					"Environment '{}' has no recorded guest agent installation. Installing an agent over SSH requires VM image provisioning with Remote Login."_f
					<< mp_Options.m_Config.m_Name
				)
			;
		}

		// The guest can retain its installed launch ID across VM starts.
		if (!mp_State.m_VMAgentLaunchID.f_IsEmpty() && (!fp_CanInstallAgent() || mp_State.m_VMAgentFingerprint == mp_AgentFingerprint))
			mp_LaunchID = mp_State.m_VMAgentLaunchID;
		else
			mp_LaunchID = fg_RandomID();

		co_await fp_CreateConnectSettings(fg_Move(_Agent));

		if (mp_State.m_VMMACAddress.f_IsEmpty())
			mp_State.m_VMMACAddress = fg_GenerateVMMACAddress();

		co_return CPreparedEnvironment{.m_State = mp_State, .m_LaunchID = mp_LaunchID};
	}

	TCFuture<void> CVMEnvironmentActor::f_Launch()
	{
		// If startup aborts, leave the launched machine for the operation that requested the stop.
		auto CheckAborted = co_await fg_OnResume
			(
				[this]() -> CExceptionPointer
				{
					return fp_CheckStartAborted();
				}
			)
		;

		mp_Machine = co_await fp_CreateMachine();

		co_await (mp_Machine(&CVirtualMachineActor::f_Start) % "Failed to start VM");

		co_return {};
	}

	TCFuture<CEnvironmentAgentSetup> CVMEnvironmentActor::f_SetupAgent()
	{
		CEnvironmentAgentSetup Setup;

		if (!fp_CanInstallAgent())
		{
			fp_SetStatus("VM running, waiting for the agent installed in the guest");

			Setup.m_State = mp_State;
			Setup.m_ConnectTimeout = 600.0;
			Setup.m_ConnectTimeoutError = "Timed out waiting for the existing VM agent to connect. The image has no Remote Login provisioning for AppManager to"
				" install a replacement agent"
			;

			co_return fg_Move(Setup);
		}

		fp_SetStatus("VM running, setting up the agent");

		CVMAgentInstaller::CGuest Guest{.m_Provisioning = mp_Provisioning};
		Guest.m_Address = co_await mp_Machine(&CVirtualMachineActor::f_GetGuestAddress);

		bool bInstalled = co_await
			(
				mp_AgentInstaller.f_Install
				(
					fg_Move(Guest)
					, mp_AgentExecutable
					, mp_ConnectSettings
					, [this](CStr const &_Status)
					{
						fp_SetStatus(_Status);
					}
				)
				% "Failed to set up the environment agent through SSH"
			)
		;

		if (bInstalled)
		{
			mp_State.m_VMAgentLaunchID = mp_LaunchID;
			mp_State.m_VMAgentFingerprint = mp_AgentFingerprint;

			fp_SetStatus("Agent installed, waiting for agent");
		}

		Setup.m_State = mp_State;
		Setup.m_ConnectTimeoutError = "Timed out waiting for the environment agent in the VM to connect";

		co_return fg_Move(Setup);
	}

	TCFuture<CStr> CVMEnvironmentActor::f_GetAgentLog()
	{
		if (!fp_CanInstallAgent())
			co_return {};

		if (!mp_Machine)
			co_return CStr("The virtual machine is not running");

		CVMAgentInstaller::CGuest Guest{.m_Provisioning = mp_Provisioning};
		Guest.m_Address = co_await (mp_Machine(&CVirtualMachineActor::f_GetGuestAddress) % "Failed to get the guest address");

		co_return co_await mp_AgentInstaller.f_FetchAgentLog(fg_Move(Guest));
	}

	TCFuture<void> CVMEnvironmentActor::f_SetAgentConnected(bool _bConnected)
	{
		mp_AgentInstaller.f_SetAgentConnected(_bConnected);

		co_return {};
	}

	void CVMEnvironmentActor::fp_AbortStart()
	{
		CEnvironmentActor::fp_AbortStart();

		mp_AgentInstaller.f_Abort();
	}

	TCFuture<void> CVMEnvironmentActor::fp_StopInstance(bool _bGuestShutsDown)
	{
		mp_TicketSubscription.f_Clear();

		if (!mp_Machine)
			co_return {};

		// Give a guest that accepted shutdown time to power off. A host stop can display a confirmation dialog in a logged-in VM.
		if (_bGuestShutsDown)
		{
			auto WaitResult = co_await fg_TempCopy(mp_Machine)(&CVirtualMachineActor::f_WaitForStop, 120.0).f_Wrap();
			if (!WaitResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Failed to wait for the guest for environment '{}' to power off: {}"
						, mp_Options.m_Config.m_Name
						, WaitResult.f_GetExceptionStr()
					)
				;
			}
			else if (!*WaitResult)
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Guest '{}' did not power off after accepting the shutdown request", mp_Options.m_Config.m_Name);

			if (!mp_Machine)
				co_return {};
		}

		co_await fg_TempCopy(mp_Machine)(&CVirtualMachineActor::f_Stop).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop environment virtual machine");

		if (mp_Machine)
			co_await fg_Move(mp_Machine).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment virtual machine");

		co_return {};
	}

	TCFuture<void> CVMEnvironmentActor::fp_ForceStop()
	{
		if (mp_Machine)
			co_await fg_TempCopy(mp_Machine)(&CVirtualMachineActor::f_ForceStop);

		co_return {};
	}

	TCFuture<void> CVMEnvironmentActor::fp_Destroy()
	{
		fp_AbortStart();
		mp_TicketSubscription.f_Clear();

		if (mp_Machine)
		{
			co_await fp_ForceStop().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to force-stop environment virtual machine");

			if (mp_Machine)
				co_await fg_Move(mp_Machine).f_Destroy().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy environment virtual machine");
		}

		co_return co_await CActor::fp_Destroy();
	}

	TCFuture<void> CVMEnvironmentActor::fp_CheckHost()
	{
		auto &Config = mp_Options.m_Config;

		if (Config.m_Settings.m_VMBackend == "MacOSVirtualization")
			mp_Backend = EVirtualizationBackend_MacOSVirtualization;
		else if (!Config.m_Settings.m_VMBackend.f_IsEmpty())
			co_return DMibErrorInstance("Cannot start environment '{}': unknown VM backend '{}'"_f << Config.m_Name << Config.m_Settings.m_VMBackend);

		if (!fg_IsVirtualizationBackendAvailable(mp_Backend))
			co_return DMibErrorInstance("Cannot start environment '{}': no virtualization backend is available on this host"_f << Config.m_Name);

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory = Config.m_VMBundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (!bBundleExists)
			co_return DMibErrorInstance("Cannot start environment '{}': VM image bundle '{}' does not exist"_f << Config.m_Name << Config.m_VMBundleDirectory);

		co_return {};
	}

	bool CVMEnvironmentActor::fp_CanInstallAgent() const
	{
		return (bool)mp_Provisioning && mp_Provisioning.m_bEnableRemoteLogin;
	}

	// Authenticate the VM daemon with a ticket because it does not have the standard-stream startup handshake.
	TCFuture<void> CVMEnvironmentActor::fp_CreateConnectSettings(CEnvironmentAgentParams _Agent)
	{
		auto Ticket = co_await mp_Options.m_TrustManager
			(
				&CDistributedActorTrustManager::f_GenerateConnectionTicket
				, _Agent.m_Address
				, g_ActorFunctor / [this](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _CertificateRequest) -> TCFuture<void>
				{
					co_return co_await mp_Options.m_Events.m_fOnAgentHostID(_HostID);
				}
				, nullptr
			)
		;

		mp_TicketSubscription = fg_Move(Ticket.m_NotificationsSubscription);

		CEJsonSorted ConnectJson;
		ConnectJson["Address"] = _Agent.m_Address.f_Encode();
		ConnectJson["LaunchID"] = mp_LaunchID;
		ConnectJson["Ticket"] = CStr(Ticket.m_Ticket.f_ToStringTicket());
		ConnectJson["HostPort"] = int64(gc_EnvironmentVMAgentHostPort);
		ConnectJson["SocketPath"] = mp_Options.m_Config.m_AgentSocketPath;

		// The agent applies this host name at startup. A running daemon keeps its name when the connection file is refreshed.
		ConnectJson["EnvironmentHostName"] = _Agent.m_HostName;

		mp_ConnectSettings = ConnectJson.f_ToString();

		co_return {};
	}

	auto CVMEnvironmentActor::fp_CreateMachine() -> TCFuture<TCActor<CVirtualMachineActor>>
	{
		CEnvironmentInstanceConfig InstanceConfig = mp_Options.m_Config;
		InstanceConfig.m_State = mp_State;

		CVirtualMachineConfig Config = fg_BuildEnvironmentVMConfig(InstanceConfig);
		Config.m_Provisioning = mp_Provisioning;

#ifdef DPlatformFamily_macOS
		bool bWindow = mp_Options.m_bVMWindow;
		if (bWindow && !fg_HasGraphicalSession())
		{
			bWindow = false;

			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "The VM window setting is on but no graphical session is available; starting environment '{}' without a window"
					, mp_Options.m_Config.m_Name
				)
			;
		}

		if (bWindow)
		{
			// Store the window host configuration outside directories writable by application accounts because the process runs with
			// AppManager privileges.
			CStr ConfigPath = mp_Options.m_RootDirectory / "VMWindow" / ("{}.json"_f << mp_Options.m_Config.m_Name);
			CStr ConfigContents = fg_BuildVMWindowConfig(Config, mp_Options.m_Config.m_Settings.m_VMBackend, fg_Format("AppManager Environment '{}'", mp_Options.m_Config.m_Name))
				.f_ToString()
			;

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						g_Dispatch(BlockingActorCheckout)
						/ [ConfigPath, ConfigContents]()
						{
							// Keep the window configuration private because it can contain guest administrator credentials.
							CFile::fs_CreateDirectory(CFile::fs_GetPath(ConfigPath));
							CFile::fs_WriteStringToFile(ConfigPath, ConfigContents, true, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid);
						}
						% "Failed to write the window host configuration"
					)
				;
			}

			co_return fg_ConstructActor<CVMWindowHostActor>(fg_Move(ConfigPath), fg_TempCopy(mp_Options.m_RootDirectory), "Environment/{}/VMWindow"_f << mp_Options.m_Config.m_Name);
		}
#endif

		co_return fg_CreateVirtualMachine(mp_Backend, fg_Move(Config));
	}
}
