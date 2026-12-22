// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>
#include <Mib/Cryptography/UUID>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	// Other host accounts can't create the socket directories first, which would block the listen, in the AppManager's root directory or /var/run,
	// but they can in the temporary directory that a non-root AppManager falls back to when a socket path in its root directory is too long. A
	// VM guest agent listens on the same path in the guest, so that the connection tickets of the listen name a path that works on both sides.
	auto fg_AppManager_EnvironmentSocketDirectory(NStr::CStr const &_RootDirectory, NStr::CStr const &_EnvironmentName, bool _bRunningAsRoot) -> CAppManagerEnvironmentSocketDirectory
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
				Directory.m_SocketPath = Directory.m_EnvironmentDirectory / "Agent.socket";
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

	// Leave the shared and environment directories traversable for clients such as VM windows.
	void fg_AppManager_PrepareEnvironmentSocketDirectory(CAppManagerEnvironmentSocketDirectory const &_Directory)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		if (!_Directory.m_SharedDirectory.f_IsEmpty())
			NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_SharedDirectory);

		NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_EnvironmentDirectory);
	}
}

namespace NMib::NCloud::NAppManager
{
	// The host's virtio forwarder delivers VM connections to this Unix-domain socket.
	bool CAppManagerActor::CEnvironmentManager::fp_EnvironmentUsesAgentSocket(CEnvironment const &_Environment)
	{
		return _Environment.m_Settings.f_Traits().m_bRunsInGuest;
	}

	CAppManagerEnvironmentSocketDirectory CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentAgentSocketDirectory(CEnvironment const &_Environment)
	{
		return fg_AppManager_EnvironmentSocketDirectory(mp_pThis->mp_State.m_RootDirectory, _Environment.m_Name, CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot);
	}

	CStr CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentAgentSocketPath(CEnvironment const &_Environment)
	{
		return fp_GetEnvironmentAgentSocketDirectory(_Environment).m_SocketPath;
	}

	TCFuture<NWeb::NHTTP::CUrl> CAppManagerActor::CEnvironmentManager::fp_EnsureAgentSocketListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// A VM guest reaches the socket over virtio because its network cannot reach the host.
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

		// The listen sets the mode on the staged socket without following links.
		NWeb::NHTTP::CUrl ListenUrl;
		if (!ListenUrl.f_Decode("wss://[UNIX(666):{}]/"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment)))
			co_return DMibErrorInstance("Failed to create the environment agent socket address");

		CDistributedActorTrustManager_Address Address;
		Address.m_URL = CDistributedAppActor_Settings::fs_GetLocalSocketURL("UNIX(666):{}"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment), ELocalSocketFlag::mc_None);

		if (!co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
		{
			co_await (mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, Address, 0) % "Failed to add the environment agent listen");

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Added listen '{}' for environment '{}'", Address.m_URL.f_Encode(), _pEnvironment->m_Name);
		}

		co_return Address.m_URL;
	}

	TCFuture<NWeb::NHTTP::CUrl> CAppManagerActor::CEnvironmentManager::f_EnsureEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
			co_return mp_pThis->mp_State.m_LocalAddress;

		co_return co_await fp_EnsureAgentSocketListen(_pEnvironment);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_RemoveEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!fp_EnvironmentUsesAgentSocket(*_pEnvironment))
			co_return {};

		CStr ListenUrl = "wss://[UNIX(666):{}]/"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment);

		CDistributedActorTrustManager_Address Address;
		if (!Address.m_URL.f_Decode(ListenUrl))
			co_return DMibErrorInstance("Failed to decode the environment listen address '{}'"_f << ListenUrl);

		if (!co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
			co_return {};

		co_await (mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RemoveListen, Address) % "Failed to remove the environment listen");

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Removed listen '{}' of environment '{}'", ListenUrl, _pEnvironment->m_Name);

		co_return {};
	}
}
