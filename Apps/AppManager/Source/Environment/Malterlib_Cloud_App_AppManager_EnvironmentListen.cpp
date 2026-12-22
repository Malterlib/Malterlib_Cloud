// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include <Mib/Cryptography/UUID>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	auto fg_AppManager_EnvironmentSocketDirectory(NStr::CStr const &_RootDirectory, NStr::CStr const &_EnvironmentName, bool _bContainer, bool _bRunningAsRoot)
		-> CAppManagerEnvironmentSocketDirectory
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		static NCryptography::CUniversallyUniqueIdentifier s_SocketDirectoryUUID("8F90EF58-4429-4746-B84B-E681D694E60E", NCryptography::EUniversallyUniqueIdentifierFormat_Bare);

		// Include the AppManager installation and environment in the socket directory name and leave room for the platform's socket path
		// limit.
		CStr Name = NCryptography::fg_GetHashedUuidString(_RootDirectory / _EnvironmentName, s_SocketDirectoryUUID, NCryptography::EUniversallyUniqueIdentifierFormat_AlphaNum).f_Left(16);

		auto fDirectory = [&](CStr const &_Parent, bool _bShared)
			{
				CAppManagerEnvironmentSocketDirectory Directory;
				if (_bShared)
					Directory.m_SharedDirectory = _Parent;
				Directory.m_EnvironmentDirectory = _Parent / Name;
				Directory.m_SocketDirectory = _bContainer ? Directory.m_EnvironmentDirectory / "Socket" : Directory.m_EnvironmentDirectory;
				Directory.m_SocketPath = Directory.m_SocketDirectory / "Agent.socket";
				return Directory;
			}
		;

		auto Directory = fDirectory(_RootDirectory / "Sockets", true);
		if (Directory.m_SocketPath.f_GetLen() <= NSys::NNetwork::fg_GetMaxUnixSocketNameLength())
			return Directory;

		if (_bRunningAsRoot)
			return fDirectory("/var/run/MalterlibAppManager", true);

		// A listen for the previous path stays registered, but unused, if the temporary directory changes between runs
		Directory = fDirectory(CFile::fs_GetRawTemporaryDirectory(), false);
		if (Directory.m_SocketPath.f_GetLen() <= NSys::NNetwork::fg_GetMaxUnixSocketNameLength())
			return Directory;

		return fDirectory("/tmp", false);
	}

	// Check the parent of the container's socket mount without following links. On POSIX, verify its owner before restricting access. Leave
	// the shared and socket directories traversable for clients such as VM windows.
	void fg_AppManager_PrepareEnvironmentSocketDirectory(CAppManagerEnvironmentSocketDirectory const &_Directory)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		if (!_Directory.m_SharedDirectory.f_IsEmpty())
			NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_SharedDirectory);

		if (_Directory.m_SocketDirectory != _Directory.m_EnvironmentDirectory)
		{
			CStr const &PrivateDirectory = _Directory.m_EnvironmentDirectory;
			constexpr EFileAttrib c_PrivateAttributes = EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;

			if (!CFile::fs_FileExists(PrivateDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
				CFile::fs_CreateDirectory(PrivateDirectory, c_PrivateAttributes, c_PrivateAttributes);

			EFileAttrib Attributes = CFile::fs_GetAttributesOnLink(PrivateDirectory);
			if ((Attributes & EFileAttrib_Link) || !(Attributes & EFileAttrib_Directory))
				DMibError("Environment socket directory '{}' is not a directory"_f << PrivateDirectory);

#ifndef DPlatformFamily_Windows
			CStr Owner = CFile::fs_GetOwnerOnLink(PrivateDirectory);
			CStr User = NSys::fg_UserManagement_GetProcessEffectiveUserName();
			if (Owner != User)
				DMibError("Environment socket directory '{}' is owned by '{}' instead of '{}'"_f << PrivateDirectory << Owner << User);
#endif

			// The temporary fallback requires a parent directory that protects this user's entries from replacement by other users.
			CFile::fs_SetAttributes(PrivateDirectory, c_PrivateAttributes);
		}

		NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_SocketDirectory);
	}
}

namespace NMib::NCloud::NAppManager
{
	// The host's virtio forwarder delivers VM connections to this Unix-domain socket.
	bool CAppManagerActor::CEnvironmentManager::fp_EnvironmentUsesAgentSocket(CEnvironment const &_Environment)
	{
		auto Traits = _Environment.m_Settings.f_Traits();
		if (Traits.m_bHasContainer)
			return f_GetContainerRuntime(_Environment).f_UsesAgentSocket();

		return Traits.m_bRunsInGuest;
	}

	CAppManagerEnvironmentSocketDirectory CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentAgentSocketDirectory(CEnvironment const &_Environment)
	{
		return fg_AppManager_EnvironmentSocketDirectory
			(
				mp_pThis->mp_State.m_RootDirectory
				, _Environment.m_Name
				, _Environment.m_Settings.f_Traits().m_bHasContainer
				, CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot
			)
		;
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentAgentSocketPath(CEnvironment const &_Environment)
	{
		return fp_GetEnvironmentAgentSocketDirectory(_Environment).m_SocketPath;
	}

	TCFuture<NWeb::NHTTP::CUrl> CAppManagerActor::CEnvironmentManager::fp_EnsureAgentSocketListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
#ifndef DPlatformFamily_Linux
		if (_pEnvironment->m_Settings.f_Traits().m_bHasContainer)
			co_return DMibErrorInstance("Docker environments need a Linux host. On macOS, use the AppleContainer or Colima container runtime.");
#endif
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [SocketDirectory = fp_GetEnvironmentAgentSocketDirectory(*_pEnvironment)]()
					{
						fg_AppManager_PrepareEnvironmentSocketDirectory(SocketDirectory);
					}
					% "Failed to prepare the environment agent socket directory"
				)
			;
		}

		// Set permissions on the staged socket without following links. The container mounts its directory read-only.
		CDistributedActorTrustManager_Address Address;
		Address.m_URL = CDistributedAppActor_Settings::fs_GetLocalSocketURL("UNIX(666):{}"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment), ELocalSocketFlag::mc_None);

		if (!co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
		{
			co_await (mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, Address, 0) % "Failed to add the environment agent listen");

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Added listen '{}' for environment '{}'", Address.m_URL.f_Encode(), _pEnvironment->m_Name);
		}

		co_return Address.m_URL;
	}

	TCFuture<CStr> CAppManagerActor::CEnvironmentManager::fp_FindHostAddressForContainers(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		CContainerRuntime Runtime = f_GetContainerRuntime(*_pEnvironment);

		if (Runtime.m_bColimaSystem)
			co_return "192.168.5.2";

		CStr Network = _pEnvironment->m_Settings.m_ContainerNetwork;
		if (Network.f_IsEmpty())
			Network = "default";

		// Inspect the network by name. Container creation uses the original setting with its attachment options.
		if (aint iOptions = Network.f_Find(","); iOptions >= 0)
			Network = Network.f_Left(iOptions);

		auto Launch = Runtime.f_Command(fg_CreateVector<CStr>("network", "inspect", Network), "AppleContainer/NetworkInspect");
		Launch.m_SimpleFlags = CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode;

		auto Result = co_await mp_pThis->mp_Shutdown.f_Launcher()(&CProcessLauncherActor::f_LaunchShortCommand, fg_Move(Launch), CProcessLauncherActor::mc_ShortCommandTimeout).f_Wrap();
		if (!Result)
			co_return DMibErrorInstance("Failed to inspect container network '{}': {}"_f << Network << Result.f_GetExceptionStr());

		CStr HostAddress;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the container network inspect output");

			CJsonOrdered Json = CJsonOrdered::fs_FromString(Result->f_GetStdOut());
			if (Json.f_IsArray())
			{
				for (auto &Item : Json.f_Array())
				{
					if (auto *pStatus = Item.f_GetMember("status"))
					{
						if (auto *pGateway = pStatus->f_GetMember("ipv4Gateway"))
							HostAddress = pGateway->f_AsString();
					}

					break;
				}
			}
		}

		if (HostAddress.f_IsEmpty())
			co_return DMibErrorInstance("Container network '{}' has no reported IPv4 gateway"_f << Network);

		co_return HostAddress;
	}

	TCFuture<NWeb::NHTTP::CUrl> CAppManagerActor::CEnvironmentManager::f_EnsureEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
			co_return mp_pThis->mp_State.m_LocalAddress;

		if (fp_EnvironmentUsesAgentSocket(*_pEnvironment))
			co_return co_await fp_EnsureAgentSocketListen(_pEnvironment);

		CStr HostAddress = co_await fp_FindHostAddressForContainers(_pEnvironment);

		for (aint Attempt = 0;; ++Attempt)
		{
			bool bNewPort = false;
			if (!_pEnvironment->m_ListenPort)
			{
				bNewPort = true;

				CStr Random = fg_RandomID();
				uint32 Seed = 0;
				ch8 const *pRandom = Random.f_GetStr();
				for (umint iChar = 0; iChar < Random.f_GetLen(); ++iChar)
					Seed = Seed * 31 + uint32(uint8(pRandom[iChar]));

				_pEnvironment->m_ListenPort = 20000 + Seed % 40000;
			}

			// Bind the wildcard address so a persisted listen can restore before the shared network is ready. Advertise the address the
			// guest can reach.
			NWeb::NHTTP::CUrl ListenUrl;
			if (!ListenUrl.f_Decode("wss://0.0.0.0:{}/"_f << _pEnvironment->m_ListenPort))
				co_return DMibErrorInstance("Could not construct the environment's listen address");

			NWeb::NHTTP::CUrl AgentUrl;
			if (!AgentUrl.f_Decode("wss://{}:{}/"_f << HostAddress << _pEnvironment->m_ListenPort))
				co_return DMibErrorInstance("Failed to create the environment agent address for host '{}'"_f << HostAddress);

			// Reuse a port already held by an environment listen. A listen on an otherwise unused port may belong to another service, so
			// choose a different port.
			bool bEnvironmentPort = !bNewPort;
			for (auto &pEnvironment : m_Environments)
			{
				if (pEnvironment != _pEnvironment && pEnvironment->m_ListenPort == _pEnvironment->m_ListenPort)
					bEnvironmentPort = true;
			}

			CDistributedActorTrustManager_Address DirectAddress;
			DirectAddress.m_URL = AgentUrl;

			CDistributedActorTrustManager_Address Address;
			Address.m_URL = ListenUrl;

			bool bHasDirectListen = co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, DirectAddress);
			bool bHasListen = co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address);

			if (!bEnvironmentPort && (bHasDirectListen || bHasListen))
			{
				_pEnvironment->m_ListenPort = 0;

				if (Attempt == 2)
					co_return DMibErrorInstance("Failed to find a free port for the environment listen: '{}' is used by another listen"_f << ListenUrl.f_Encode());

				continue;
			}

			// Remove the old direct listen so restart cannot restore it alongside the replacement.
			if (bHasDirectListen)
				co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RemoveListen, DirectAddress);

			if (bHasListen)
				co_return AgentUrl;

			if (_pEnvironment->m_bDeleted)
				co_return DMibErrorInstance("Environment '{}' was removed"_f << _pEnvironment->m_Name);

			auto AddResult = co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, Address, 0).f_Wrap();
			if (AddResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Added listen '{}' for environment '{}' reached through '{}'"
						, ListenUrl.f_Encode()
						, _pEnvironment->m_Name
						, AgentUrl.f_Encode()
					)
				;

				co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save environment listen state");

				co_return AgentUrl;
			}

			if (Attempt == 2)
				co_return DMibErrorInstance("Failed to add environment listen '{}': {}"_f << ListenUrl.f_Encode() << AddResult.f_GetExceptionStr());

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Failed to add environment listen '{}', trying another port: {}", ListenUrl.f_Encode(), AddResult.f_GetExceptionStr());

			// The trust manager's listen check cannot detect a port held by another process.
			_pEnvironment->m_ListenPort = 0;
		}
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_RemoveEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		TCVector<CStr> ListenUrls;

		// Keep the shared wildcard listen until the last environment using its port is removed.
		if (_pEnvironment->m_ListenPort)
		{
			bool bShared = false;
			for (auto &pEnvironment : m_Environments)
			{
				if (pEnvironment != _pEnvironment && pEnvironment->m_ListenPort == _pEnvironment->m_ListenPort)
					bShared = true;
			}

			if (!bShared)
				ListenUrls.f_Insert("wss://0.0.0.0:{}/"_f << _pEnvironment->m_ListenPort);
		}

		if (fp_EnvironmentUsesAgentSocket(*_pEnvironment))
		{
			ListenUrls.f_Insert
				(
					CDistributedAppActor_Settings::fs_GetLocalSocketURL("UNIX(666):{}"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment), ELocalSocketFlag::mc_None).f_Encode()
				)
			;
		}

		for (auto &ListenUrl : ListenUrls)
		{
			CDistributedActorTrustManager_Address Address;
			if (!Address.m_URL.f_Decode(ListenUrl))
				co_return DMibErrorInstance("Failed to decode the environment listen address '{}'"_f << ListenUrl);

			if (!co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
				continue;

			co_await (mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RemoveListen, Address) % "Failed to remove the environment listen");

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Removed listen '{}' of environment '{}'", ListenUrl, _pEnvironment->m_Name);
		}

		co_return {};
	}
}
