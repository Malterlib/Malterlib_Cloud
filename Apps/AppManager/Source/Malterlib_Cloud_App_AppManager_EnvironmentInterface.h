// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Cloud/AppManager>
#include <Mib/Cloud/VersionManager>

namespace NMib::NCloud::NAppManager
{
	/// The agent shares this unpublished interface only with hosts allowed by its trust manager.
	struct CAppManagerEnvironmentInterface : public NConcurrency::CActor
	{
		// The initial interface uses the 0x107 stream layouts. No agent with earlier layouts of this interface was released, so they don't need
		// a version of their own. Gate fields added to those layouts on a new interface version.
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

			NStr::CStr m_AutoUpdateConfig;                                                         /// The host's AutoUpdate object encoded as EJSON. Empty selects monitoring only.
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_OSDependencies;      /// Maps OS selectors to the environment packages required before launches.
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_AgentOSDependencies; /// Maps OS selectors to the dependencies of the agent's own application.
		};

		struct CEnvironmentLaunch
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Name;
			NStr::CStr m_Directory;                                                           /// Empty for environment-managed storage. Local agents use the host directory.
			NStr::CStr m_Executable;
			NContainer::TCVector<NStr::CStr> m_Parameters;
			NStr::CStr m_RunAsUser;
			NStr::CStr m_RunAsGroup;
			bool m_bRunAsUserHasShell = false;
			NStr::CStrSecure m_RunAsUserPassword;                                             /// Set only on Windows. Local agents use it to log on to host-created accounts.
			bool m_bDistributedApp = false;
			NStr::CStr m_InterfaceAddress;                                                    /// The application's distributed interface connects directly to this host address.
			NStr::CStr m_LaunchID;                                                            /// The application registers with this launch ID assigned by the host.
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<NStr::CStr>> m_OSDependencies; /// The agent installs the matching packages inside the environment.
			NContainer::TCVector<NStr::CStr> m_LowPortExecutables;                            /// Paths are relative to the application directory.
		};

		struct CEnvironmentScript
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Description;
			NStr::CStr m_Script;                  /// The agent expands the configured path against the directory inside the environment.
			NStr::CStr m_Application;             /// Used to find the working directory when m_Directory is empty.
			NStr::CStr m_Directory;               /// Empty when the environment manages the application storage.
			NStr::CStr m_Parameter;
			NContainer::TCMap<NStr::CStr, NStr::CStr> m_Environment;
			NStr::CStr m_RunAsUser;               /// The agent resolves the configured account name.
			NStr::CStr m_RunAsGroup;              /// The agent resolves the configured group name.
			NStr::CStrSecure m_RunAsUserPassword; /// Set only on Windows. Local agents use it to log on to host-created accounts.
			bool m_bRunAsUserHasShell = false;
		};

		struct CStageFileContents
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NConcurrency::TCAsyncGenerator<NContainer::CIOByteVector> m_DataGenerator;
			NConcurrency::TCActorSubscriptionWithID<> m_Subscription;
			uint64 m_StartPosition;
		};

		struct CStageFile
		{
			using CDownloadFileContents = CStageFileContents;

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_FilePath;
			NFile::EFileAttrib m_FileAttributes = NFile::EFileAttrib_None;
			NTime::CTime m_WriteTime;
			uint64 m_FileSize = 0;
			NStr::CStr m_SymlinkContents;
			NConcurrency::TCActorFunctorWithID<NConcurrency::TCFuture<CStageFileContents> (uint64 _StartPosition, NCryptography::CHashDigest_SHA256 _StartDigest)> m_fGetDataGenerator;
		};

		struct CApplicationStage
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Name;
			uint64 m_QueueSize = NFile::gc_IdealNetworkQueueSize;
			NStorage::TCOptional<NConcurrency::TCAsyncGeneratorWithID<CStageFile>> m_FilesGenerator;
			NStr::CStr m_RunAsUser; /// The staged files belong to the account that will run the new version.
			NStr::CStr m_RunAsGroup;
			bool m_bRunAsUserHasShell = false;
		};

		struct CApplicationStageResult
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_StageID;
			NStr::CStr m_Directory;                                                        /// Application directory as seen by the agent.
			NStr::CStr m_StageDirectory;                                                   /// Staging directory as seen by the agent and guest update scripts.
			NConcurrency::TCActorFunctorWithID<NConcurrency::TCFuture<void> ()> m_fFinish; /// Waits for the receive. Dropping it uncalled aborts an in-flight receive.
		};

		struct CApplicationApply
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_Name;
			NStr::CStr m_StageID;
			/// Paths are relative to the stage. Files and links move to the corresponding application paths, and directory entries are created there.
			NContainer::TCVector<NStr::CStr> m_Files;
			NContainer::TCVector<NStr::CStr> m_OldFiles; /// Installed paths to clean up before moving staged entries. Keep nonempty directories and entries below linked parents.
			NStr::CStr m_RunAsUser;
			NStr::CStr m_RunAsGroup;
			bool m_bRunAsUserHasShell = false;
			bool m_bFailOnExisting = false;              /// When set, only TempVersion, lost+found, .home and .tmp may already exist.
			NStr::CStr m_VersionExtraInfo;               /// Encoded metadata for platform-specific installation, such as low-port capabilities.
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
		virtual NConcurrency::TCFuture<void> f_RunScript(CEnvironmentScript _Script) = 0;

		virtual NConcurrency::TCFuture<CApplicationStageResult> f_StageApplicationFiles(CApplicationStage _Stage) = 0;
		virtual NConcurrency::TCFuture<void> f_ApplyApplicationFiles(CApplicationApply _Apply) = 0;
		virtual NConcurrency::TCFuture<void> f_DiscardApplicationStage(NStr::CStr _Name, NStr::CStr _StageID) = 0;
		virtual NConcurrency::TCFuture<void> f_RemoveApplicationStorage(NStr::CStr _Name) = 0;

		virtual NConcurrency::TCFuture<void> f_ConfigureAgent(CAgentConfig _Config) = 0;

		virtual NConcurrency::TCFuture<void> f_ShutdownEnvironment() = 0;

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

		virtual NConcurrency::TCFuture<void> f_RequestEnvironmentRestart(NStr::CStr _Reason) = 0;

		static constexpr ch8 const *mc_pDefaultNamespace = "com.malterlib/Cloud/AppManagerEnvironmentHost";
	};
}
