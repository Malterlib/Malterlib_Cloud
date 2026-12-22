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
		return _Environment.m_Settings.f_Traits().m_bRunsInGuest;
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
			co_return DMibErrorInstance("Docker environments need a Linux host.");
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
