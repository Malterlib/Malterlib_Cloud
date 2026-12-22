// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Cloud/AppManager>

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerEnvironmentInterface : public NConcurrency::CActor
	{
		enum EProtocolVersion : uint32
		{
			EProtocolVersion_Min       = 0x107
			, EProtocolVersion_Current = 0x107
		};

		struct CAgentInfo
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Platform;
			NStr::CStr m_PlatformFamily;
		};

		struct CAgentConfig
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_OSDependencies;      /// Maps OS selectors to the environment packages required before launches.
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_AgentOSDependencies; /// Maps OS selectors to the dependencies of the agent's own application.
		};

		struct CEnvironmentLaunch
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Name;
			NStr::CStr m_Directory;                                                           /// Local agents use the host directory.
			NStr::CStr m_Executable;
			NContainer::TCVector<NStr::CStr> m_Parameters;
			NStr::CStr m_RunAsUser;
			NStr::CStr m_RunAsGroup;
			bool m_bRunAsUserHasShell = false;
			NStr::CStrSecure m_RunAsUserPassword;                                             /// Password for a Windows Local agent to use the host-created account.
			bool m_bDistributedApp = false;
			NStr::CStr m_InterfaceAddress;
			NStr::CStr m_LaunchID;
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_OSDependencies; /// The agent installs the matching packages inside the environment.
			NContainer::TCVector<NStr::CStr> m_LowPortExecutables;                            /// Paths are relative to the application directory.
		};

		struct CEnvironmentScript
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Description;
			NStr::CStr m_Script;                  /// The agent expands the configured path against the directory inside the environment.
			NStr::CStr m_Directory;
			NStr::CStr m_Parameter;
			NContainer::TCMap<NStr::CStr, NStr::CStr> m_Environment;
			NStr::CStr m_RunAsUser;               /// The agent resolves the configured account name.
			NStr::CStr m_RunAsGroup;              /// The agent resolves the configured group name.
			NStr::CStrSecure m_RunAsUserPassword; /// Password for a Windows Local agent to use the host-created account.
			bool m_bRunAsUserHasShell = false;
		};

		struct CApplicationStateChange
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Application;
			NStr::CStr m_Status;
			CAppManagerInterface::EStatusSeverity m_StatusSeverity = CAppManagerInterface::EStatusSeverity_None;
		};

		CAppManagerEnvironmentInterface();
		~CAppManagerEnvironmentInterface();

		virtual NConcurrency::TCFuture<CAgentInfo> f_GetAgentInfo() = 0;

		virtual NConcurrency::TCFuture<NStr::CStr> f_LaunchApplication(CEnvironmentLaunch _Launch) = 0;
		virtual NConcurrency::TCFuture<uint32> f_StopApplication(NStr::CStr _Name) = 0;
		virtual NConcurrency::TCFuture<uint32> f_TerminateApplication(NStr::CStr _Name) = 0;
		virtual NConcurrency::TCFuture<void> f_RunScript(CEnvironmentScript _Script) = 0;

		virtual NConcurrency::TCFuture<void> f_ConfigureAgent(CAgentConfig _Config) = 0;

		static constexpr ch8 const *mc_pDefaultNamespace = "com.malterlib/Cloud/AppManagerEnvironment";
	};

	/// The host AppManager publishes this interface for its environment agents.
	struct CAppManagerEnvironmentHostInterface : public NConcurrency::CActor
	{
		enum EProtocolVersion : uint32
		{
			EProtocolVersion_Min       = 0x105
			, EProtocolVersion_Current = 0x105
		};

		CAppManagerEnvironmentHostInterface();
		~CAppManagerEnvironmentHostInterface();

		virtual auto f_RegisterEnvironmentAgent(NStr::CStr _LaunchID, NConcurrency::TCDistributedActorInterfaceWithID<CAppManagerEnvironmentInterface> _Interface)
			-> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>> = 0
		;
		virtual NConcurrency::TCFuture<void> f_ReportApplicationState(CAppManagerEnvironmentInterface::CApplicationStateChange _Change) = 0;

		virtual NConcurrency::TCFuture<NStr::CStr> f_RequestApplicationConnectionTicket(NStr::CStr _LaunchID) = 0;

		virtual NConcurrency::TCFuture<void> f_ReportEnvironmentUpdateState(bool _bUpdating, NStr::CStr _Description) = 0;

		static constexpr ch8 const *mc_pDefaultNamespace = "com.malterlib/Cloud/AppManagerEnvironmentHost";
	};
}
