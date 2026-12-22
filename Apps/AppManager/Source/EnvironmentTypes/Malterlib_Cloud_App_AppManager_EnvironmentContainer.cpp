// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/Hashes/SHA>
#include <Mib/Cryptography/RandomID>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentContainer.h"

namespace NMib::NCloud::NAppManager
{
	CContainerEnvironmentActor::CContainerEnvironmentActor(CEnvironmentActorOptions &&_Options, CContainerEnvironmentOptions &&_ContainerOptions)
		: CEnvironmentActor(fg_Move(_Options))
		, mp_ContainerOptions(fg_Move(_ContainerOptions))
		, mp_Container(mp_ContainerOptions.m_Data.m_Container)
		, mp_AgentProcess(mp_Options)
	{
	}

	TCFuture<CPreparedEnvironment> CContainerEnvironmentActor::f_Prepare(CEnvironmentAgentParams _Agent)
	{
		auto CheckAborted = co_await fg_OnResume
			(
				[this]() -> CExceptionPointer
				{
					return fp_CheckStartAborted();
				}
			)
		;

		// Refuse an Apple named volume for any parent application because the volume lives outside the parent's directory.
		if (mp_ContainerOptions.m_Data.m_Storage == EContainerDataStorage::mc_NamedVolume && !mp_Options.m_Config.m_Settings.m_ParentApplication.f_IsEmpty())
			co_return DMibErrorInstance("Environments with a parent application need the Colima container runtime on this host");

		// Each source has one target, so such a mount would replace the one for the application data
		if (mp_Options.m_Config.m_Settings.m_ContainerExtraMounts.f_FindEqual(mp_ContainerOptions.m_Data.f_MountSource()))
			co_return DMibErrorInstance("The extra mounts cannot contain '{}', which holds the application data of the environment"_f << mp_ContainerOptions.m_Data.f_MountSource());

		mp_AgentAddress = _Agent.m_Address;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [StorageDirectory = mp_Options.m_Config.m_StorageDirectory]()
						{
							CFile::fs_CreateDirectory(StorageDirectory);
						}
					)
					% "Failed to create environment agent working directory"
				)
			;
		}

		TCActor<CContainerDataActor> Data = fg_ConstructActor<CContainerDataActor>(fg_TempCopy(mp_ContainerOptions.m_Data));
		co_await Data(&CContainerDataActor::f_Prepare);

		CAppManagerContainerLaunch Launch = fp_BuildLaunch(_Agent);
		CStr Fingerprint = fp_Fingerprint(Launch, _Agent);

		CStr ExistingContainer;
		if (Fingerprint == mp_State.m_ContainerFingerprint && !mp_State.m_ContainerLaunchID.f_IsEmpty())
			ExistingContainer = co_await mp_Container(&CContainerActor::f_Find);

		if (!ExistingContainer.f_IsEmpty())
		{
			// Attach standard streams on restart so the reused agent can request its connection ticket.
			co_await (mp_Container(&CContainerActor::f_Stop) % "Failed to stop the container before starting it");

			mp_ClientArguments = fg_CreateVector<CStr>("start", "--attach", "--interactive", ExistingContainer);
		}
		else
		{
			co_await mp_Container(&CContainerActor::f_CheckOwner);

			// The previous container can still run after a restart of the AppManager, but its agent can't connect any more. Its applications get
			// time to stop.
			co_await (mp_Container(&CContainerActor::f_Stop) % "Failed to stop the previous container");

			// If the image pull fails, a local image can do. Without one, keep the previous container and what was installed in it.
			if (!mp_ContainerOptions.m_bImagePulled)
			{
				auto PullResult = co_await mp_Container(&CContainerActor::f_PullImage).f_Wrap();
				if (!PullResult)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to pull environment container image: {}", PullResult.f_GetExceptionStr());

					if (!co_await mp_Container(&CContainerActor::f_HasImage))
						co_return PullResult.f_GetException();
				}
			}

			// Remove the previous container by name even if its fingerprint was not saved.
			co_await (mp_Container(&CContainerActor::f_Remove) % "Failed to remove the previous container");

			mp_State.m_ContainerLaunchID = fg_RandomID();
			mp_State.m_ContainerRequestTicketMagic = fg_RandomID();
			mp_State.m_ContainerFingerprint = Fingerprint;

			mp_ClientArguments = fg_AppManager_BuildContainerRunArguments(Launch);
			mp_bCreatesContainer = true;
		}

		// Record only the mount sources supplied by AppManager. Extra runtime arguments can add mounts that it does not track.
		mp_State.m_ContainerMounts.f_Clear();
		for (auto *pMounts : {&Launch.m_Mounts, &Launch.m_ReadOnlyMounts})
		{
			for (auto &Mount : *pMounts)
				mp_State.m_ContainerMounts.f_Insert(fg_TempCopy(pMounts->fs_GetKey(Mount)));
		}

		co_return CPreparedEnvironment{.m_State = mp_State, .m_LaunchID = mp_State.m_ContainerLaunchID};
	}

	TCFuture<void> CContainerEnvironmentActor::f_Launch()
	{
		if (auto pException = fp_CheckStartAborted())
			co_return pException;

		CEnvironmentAgentProcess::CLaunch Launch;
		Launch.m_Params = mp_ContainerOptions.m_Container.m_Runtime.f_LaunchParams(fg_TempCopy(mp_ClientArguments), mp_Options.m_Config.m_StorageDirectory);
		Launch.m_LaunchID = mp_State.m_ContainerLaunchID;
		Launch.m_RequestTicketMagic = mp_State.m_ContainerRequestTicketMagic;

		co_return co_await mp_AgentProcess.f_Launch(fg_Move(Launch), mp_AgentAddress);
	}

	TCFuture<CEnvironmentAgentSetup> CContainerEnvironmentActor::f_SetupAgent()
	{
		auto Setup = co_await CEnvironmentActor::f_SetupAgent();

		if (mp_bCreatesContainer && mp_ContainerOptions.m_Container.m_Runtime.f_IsAppleContainer())
			Setup.m_ConnectTimeout = 600.0;

		co_return fg_Move(Setup);
	}

	// Stop through the runtime first and let the attached client exit. Terminate it only if it remains after the wait.
	TCFuture<void> CContainerEnvironmentActor::fp_StopInstance(bool _bGuestShutsDown)
	{
		if (!mp_AgentProcess.f_IsLaunched())
			co_return {};

		co_await mp_Container(&CContainerActor::f_Stop).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop environment container");

		auto ExitResult = co_await mp_AgentProcess.f_WaitForExit(30.0).f_Wrap();
		if (!ExitResult)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "The agent client for environment '{}' did not exit with the container: {}"
					, mp_Options.m_Config.m_Name
					, ExitResult.f_GetExceptionStr()
				)
			;

			co_await mp_AgentProcess.f_TerminateProcessTree().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to end the agent client of a container");
		}

		co_return co_await mp_AgentProcess.f_Stop();
	}

	// Cancel the pull when startup is aborted because an image download has no fixed deadline.
	void CContainerEnvironmentActor::fp_AbortStart()
	{
		CEnvironmentActor::fp_AbortStart();

		mp_Container(&CContainerActor::f_CancelPull) > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to cancel the image pull of an environment");
	}

	// Let the manager kill the container by name because it can survive without an attached client or instance actor.
	TCFuture<void> CContainerEnvironmentActor::fp_ForceStop()
	{
		co_return {};
	}

	TCFuture<void> CContainerEnvironmentActor::fp_Destroy()
	{
		co_await mp_AgentProcess.f_Destroy();

		co_return co_await CEnvironmentActor::fp_Destroy();
	}

	CAppManagerContainerLaunch CContainerEnvironmentActor::fp_BuildLaunch(CEnvironmentAgentParams const &_Agent) const
	{
		auto &Settings = mp_Options.m_Config.m_Settings;
		bool bAppleContainer = mp_ContainerOptions.m_Container.m_Runtime.f_IsAppleContainer();

		CStr AgentRoot = gc_pContainerAgentRoot;
		CStr StateRoot = CStr(gc_pContainerDataRoot) / "Agent";

		CAppManagerContainerLaunch Launch;
		Launch.m_ContainerName = mp_ContainerOptions.m_Container.m_ContainerName;
		Launch.m_Owner = mp_ContainerOptions.m_Container.m_Owner;

		// Set the name at creation for Docker because the guest lacks the default capabilities to rename itself. Multiple AppManager
		// installations on the host can choose the same name.
		Launch.m_Hostname = _Agent.m_HostName;

		Launch.m_Image = Settings.m_ContainerImage;
		Launch.m_MemoryLimitMB = Settings.m_MemoryLimitMB;
		Launch.m_CPULimit = Settings.m_CPULimit;
		Launch.m_bReadOnly = Settings.m_bContainerReadOnly;
		Launch.m_ExtraArguments = Settings.m_ContainerExtraArguments;
		Launch.m_WorkingDirectory = AgentRoot;

		// Resolve Current when starting the container so a restart can load newly deployed agent files.
		Launch.m_Executable = AgentRoot / "Current" / CFile::fs_GetFile(_Agent.m_Executable);
		Launch.m_Parameters = {"--daemon-run-standalone", "--log-to-stderr"};

		// An empty network setting uses the runtime default, which other containers can share. The agent connects over a mounted Unix
		// socket or the runtime VM's network.
		Launch.m_Network = Settings.m_ContainerNetwork;

		Launch.m_ReadOnlyMounts[mp_ContainerOptions.m_AgentDirectory] = AgentRoot;
		Launch.m_bAppleContainer = bAppleContainer;

		Launch.m_Mounts[mp_ContainerOptions.m_Data.f_MountSource()] = gc_pContainerDataRoot;

		// Mount the socket's directory so a replacement socket is visible after AppManager restarts. Connecting does not require write
		// access to the directory.
		if (!mp_ContainerOptions.m_SocketDirectory.f_IsEmpty())
			Launch.m_ReadOnlyMounts[mp_ContainerOptions.m_SocketDirectory] = mp_ContainerOptions.m_SocketDirectory;

		for (auto &Mount : Settings.m_ContainerExtraMounts)
			Launch.m_Mounts[Settings.m_ContainerExtraMounts.fs_GetKey(Mount)] = Mount;

		if (auto &Host = mp_ContainerOptions.m_LocalHost; Launch.m_Network != "host" && !bAppleContainer && !Host.f_IsEmpty() && !Host.f_StartsWith("UNIX("))
			Launch.m_AddHosts[Host] = "host-gateway";

		// Keep agent identity in its deployment settings. Other processes in the container can inherit the launch environment.
		Launch.m_PassEnvironment =
			{
				"MalterlibDistributedAppInterfaceServerAddress"
				, "MalterlibDistributedAppInterfaceServerRequestTicket"
				, "MalterlibDistributedAppInterfaceServerLaunchID"
				, "MalterlibDistributedAppInterfaceServerOptions"
				, "MalterlibProtectedEnvironment"
				, "HOME={}/.home"_f << StateRoot
				, "TMPDIR={}/.tmp"_f << StateRoot
			}
		;

		return Launch;
	}

	CStr CContainerEnvironmentActor::fp_Fingerprint(CAppManagerContainerLaunch const &_Launch, CEnvironmentAgentParams const &_Agent) const
	{
		CAppManagerContainerLaunch Launch = _Launch;
		Launch.m_Hostname.f_Clear();

		CStr Data = mp_ContainerOptions.m_Container.m_Runtime.m_Executable;
		for (auto &Argument : fg_AppManager_BuildContainerRunArguments(Launch))
			Data += "\n{}:{}"_f << Argument.f_GetLen() << Argument;
		Data += "\n" + _Agent.m_Address.f_Encode();
		Data += "\n" + mp_ContainerOptions.m_HostID;

		return NCryptography::CHash_SHA256::fs_DigestFromData(Data.f_GetStr(), Data.f_GetLen()).f_GetString();
	}
}
