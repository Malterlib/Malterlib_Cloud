// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentAgentDeployment.h"

namespace NMib::NCloud::NAppManager
{
	CAgentDeploymentSettings const &fg_GetAgentDeploymentSettings()
	{
		// Identify the agent from its executable-side settings. An AppManager launched later in the environment can inherit environment
		// variables.
		static CAgentDeploymentSettings s_Settings = []
			{
				CAgentDeploymentSettings Settings;

				try
				{
					CStr SettingsFile = CFile::fs_GetProgramDirectory() / "AppManagerSettings.json";
					if (CFile::fs_FileExists(SettingsFile))
					{
						CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(SettingsFile, true));

						Settings.m_bEnvironmentAgent = Json.f_GetMemberValue("EnvironmentAgent", false).f_Boolean();
						Settings.m_bEnvironmentContainer = Json.f_GetMemberValue("EnvironmentContainer", false).f_Boolean();
						Settings.m_bEnvironmentLocal = Json.f_GetMemberValue("EnvironmentLocal", false).f_Boolean();
						if (auto *pValue = Json.f_GetMember("EnvironmentHostID", EJsonType_String))
							Settings.m_EnvironmentHostID = pValue->f_String();
						if (auto *pValue = Json.f_GetMember("UserGroupNameTransform", EJsonType_String))
							Settings.m_UserGroupNameTransform = pValue->f_String();
						if (auto *pValue = Json.f_GetMember("EnvironmentDataRoot", EJsonType_String))
							Settings.m_EnvironmentDataRoot = pValue->f_String();
						if (auto *pValue = Json.f_GetMember("EnvironmentStateRoot", EJsonType_String))
							Settings.m_EnvironmentStateRoot = pValue->f_String();
					}
				}
				catch (CException const &_Exception)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the deployment settings: {}", _Exception);
				}

				return Settings;
			}
			()
		;

		return s_Settings;
	}

	namespace
	{
		// Reread the executable-side connection ticket on each request so the daemon can use a ticket refreshed during SSH setup.
		TCFuture<CDistributedActorTrustManager::CTrustTicket> fg_ReadAgentConnectTicket()
		{
			CStr Contents;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
				Contents = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [ConnectFile]() -> CStr
						{
							if (!CFile::fs_FileExists(ConnectFile))
								return {};

							return CFile::fs_ReadStringFromFile(ConnectFile, true);
						}
					)
				;
			}

			if (Contents.f_IsEmpty())
				co_return DMibErrorInstance("No agent connect settings with a connection ticket found");

			CDistributedActorTrustManager::CTrustTicket TrustTicket;
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the agent connect settings");

				CEJsonSorted Json = CEJsonSorted::fs_FromString(Contents);

				CStr Ticket = Json["Ticket"].f_AsString();
				if (Ticket.f_IsEmpty())
					co_return DMibErrorInstance("The agent connect settings contain no connection ticket");

				TrustTicket = CDistributedActorTrustManager::CTrustTicket::fs_FromStringTicket(CStrSecure(Ticket));
			}

			co_return TrustTicket;
		}
	}

	// Leave the daemon's socket in place when a command uses the same executable.
	bool fg_IsDaemonRun()
	{
		NContainer::TCVector<CStr> CommandLine;
		NSys::fg_Process_GetCommandLineArgs(CommandLine);

		for (auto &Parameter : CommandLine)
		{
			if (Parameter == "--daemon-run" || Parameter == "-Service" || Parameter == "--daemon-run-debug" || Parameter == "--daemon-run-standalone")
				return true;
		}

		return false;
	}

	void fg_SetAgentAppSettings(CDistributedAppActor_Settings &o_Settings)
	{
		auto &Deployment = fg_GetAgentDeploymentSettings();

		// The launchd VM service supplies no host address in the environment. Read the address and launch ID from the connection file.
		if (o_Settings.m_InterfaceSettings.m_ServerAddress.f_IsEmpty())
		{
			try
			{
				CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
				if (CFile::fs_FileExists(ConnectFile))
				{
					CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(ConnectFile, true));

					o_Settings.m_InterfaceSettings.m_ServerAddress = Json["Address"].f_AsString();
					o_Settings.m_InterfaceSettings.m_LaunchID = Json["LaunchID"].f_AsString();

					// Set the guest name in daemon mode before the distributed identity reads it. Command-line invocations leave it alone.
					CStr HostName = Json.f_GetMemberValue("EnvironmentHostName", "").f_AsString();
					if (!HostName.f_IsEmpty() && fg_IsDaemonRun())
						fg_ApplyEnvironmentHostName(HostName);

					NStorage::TCSharedPointer<TCActorFunctor<TCFuture<CDistributedActorTrustManager::CTrustTicket> ()>> pRequestTicket = fg_Construct
						(
							g_ActorFunctor / []
							{
								return fg_ReadAgentConnectTicket();
							}
						)
					;
					o_Settings.m_InterfaceSettings.m_pRequestTicket = fg_Move(pRequestTicket);
				}
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the agent connect settings: {}", _Exception);
			}
		}

		for (auto pVariable : {"HOME", "TMPDIR"})
		{
			CStr Directory = fg_GetSys()->f_GetEnvironmentVariable(pVariable);
			if (Directory.f_IsEmpty())
				continue;

			try
			{
				if (!CFile::fs_FileExists(Directory))
					CFile::fs_CreateDirectory(Directory);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to create '{}' directory '{}': {}", pVariable, Directory, _Exception);
			}
		}

		if (!Deployment.m_EnvironmentStateRoot.f_IsEmpty())
		{
			try
			{
				if (!CFile::fs_FileExists(Deployment.m_EnvironmentStateRoot, EFileAttrib_Directory))
					CFile::fs_CreateDirectory(Deployment.m_EnvironmentStateRoot);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to create the state root '{}': {}", Deployment.m_EnvironmentStateRoot, _Exception);
			}

			o_Settings.m_RootDirectory = Deployment.m_EnvironmentStateRoot;
		}
	}
}
