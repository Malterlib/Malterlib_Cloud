// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Virtualization/VirtualMachine>

namespace NMib::NCloud::NAppManager
{
	struct CAgentDeploymentSettings;

	struct CAppManagerActor::CEnvironmentAgentRole : public CActorInternal
	{
		CEnvironmentAgentRole(CAppManagerActor *_pThis, CAgentDeploymentSettings const &_Deployment);

		bool f_IsContainer() const;
		bool f_IsLocal() const;
		bool f_IsHostConnected() const;
		CStr const &f_DataRoot() const;

		TCFuture<void> f_RemoveContainerRebootMarkers();
		TCFuture<void> f_EnsureDataRoot();
		TCFuture<void> f_EnsureApplicationAccounts();

		TCFuture<void> f_RegisterWithHost();
		void f_ForwardApplicationStateChange(CAppManagerEnvironmentInterface::CApplicationStateChange &&_Change);
		TCFuture<CStr> f_RequestApplicationConnectionTicket(CStr _LaunchID);
		TCFuture<void> f_ReportBusy();
		TCFuture<void> f_RequestRestart();

		void f_DestroyStageReceives(TCFutureVector<void> &o_Destroys);
		TCFuture<void> f_DestroyHostConnection();
		TCFuture<void> f_DestroyHostSocketForwarder();

	private:
		struct CInterface : public CAppManagerEnvironmentInterface
		{
			TCFuture<CAgentInfo> f_GetAgentInfo() override;
			TCFuture<CStr> f_LaunchApplication(CEnvironmentLaunch _Launch) override;
			TCFuture<uint32> f_StopApplication(CStr _Name) override;
			TCFuture<uint32> f_TerminateApplication(CStr _Name) override;
			TCFuture<void> f_RunScript(CEnvironmentScript _Script) override;
			TCFuture<CApplicationStageResult> f_StageApplicationFiles(CApplicationStage _Stage) override;
			TCFuture<void> f_ApplyApplicationFiles(CApplicationApply _Apply) override;
			TCFuture<void> f_DiscardApplicationStage(CStr _Name, CStr _StageID) override;
			TCFuture<void> f_RemoveApplicationStorage(CStr _Name) override;
			TCFuture<void> f_ConfigureAgent(CAgentConfig _Config) override;
			TCFuture<void> f_ShutdownEnvironment() override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

		struct CStageReceive
		{
			TCActor<CFileTransferReceive> m_Receive;
			CStr m_Name;
			CStr m_StageDirectory;
		};

		static void fsp_SetOwnersUpTo(CStr const &_Directory, CStr const &_Path, CStr const &_User, CStr const &_Group);
		static void fsp_ReassignApplicationFileOwnership(CStr const &_Directory, CStr const &_User, CStr const &_Group);
		static void fsp_CreateApplicationAccounts
			(
				CApplicationSettings const &_Settings
				, TCFunction<void (CStr const &_Info)> const &_fLogInfo
				, CStr const &_Directory
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			)
		;
		static bool fsp_RestoreApplicationAccounts(CStr const &_DataRoot, bool _bOnlyUnavailable);
		static void fsp_SetDirectoryOwnerSkippingLinks(CStr const &_Directory, CStr const &_User, CStr const &_Group);
		static void fsp_CheckNoExistingFiles(CStr const &_Directory);
		static void fsp_CheckStagedApplicationFiles(CStr const &_StageID, bool _bFailOnExisting, CStr const &_Directory);
		static void fsp_ReplaceWithStagedFiles(CAppManagerEnvironmentInterface::CApplicationApply const &_Apply, CStr const &_Directory, CStr const &_User, CStr const &_Group);
		static void fsp_ApplyStagedApplicationFiles
			(
				CAppManagerEnvironmentInterface::CApplicationApply const &_Apply
				, CStr const &_Directory
				, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			)
		;
#ifdef DPlatformFamily_Linux
		static void fsp_SetLowPortExecutableCapabilities(CStr const &_Directory, TCVector<CStr> const &_LowPortExecutables);
		static TCVector<CStr> fsp_LowPortExecutables(CStr const &_VersionExtraInfo);
#endif
		static TCFuture<void> fsp_DeleteStageDirectory(CStr _StageDirectory);

		void fp_StartHostSocketForwarder();

		CStr fp_ApplicationDirectory(CStr const &_Name);
		TCFuture<CStr> fp_InstalledApplicationDirectory(CStr _Name);
		TCFuture<void> fp_PrepareLaunch(TCSharedPointer<CApplication> _pApplication, TCVector<CStr> _LowPortExecutables, bool _bManagedStorage);
		TCFuture<void> fp_RemoveFailedLaunch(TCSharedPointer<CApplication> _pApplication);
		TCFuture<uint32> fp_StopApplication(CStr _Name, bool _bTerminate);

		TCFuture<void> fp_RegisterWithHost(TCDistributedActor<CAppManagerEnvironmentHostInterface> _Host, CStr _LaunchID);
		auto fp_FinishStage(CStr _StageID, CApplicationSettings _Settings, CStr _Directory, TCFuture<CFileTransferResult> _ReceiveFilesFuture) -> TCFuture<void>;
		TCFuture<void> fp_AbortStage(CStr _StageID);
		TCFuture<CActorSubscription> fp_SequenceFiles(CStr _Name);

		CAppManagerActor *mp_pThis;

		CStr mp_HostID;             /// The host ID of the AppManager that deployed the agent.
		CStr mp_DataRoot;           /// The root of the application storage that the environment manages, empty without one.
		bool mp_bContainer = false; /// A container uses the kernel of its host or outer VM.
		bool mp_bLocal = false;     /// A Local agent shares the OS of the host, which the host AppManager maintains.

		TCDistributedActorInstance<CInterface> mp_Interface;
		TCTrustedActorSubscription<CAppManagerEnvironmentHostInterface> mp_HostActors;
		TCDistributedActor<CAppManagerEnvironmentHostInterface> mp_HostActor;
		CActorSubscription mp_HostRegistration;
		TCActor<NVirtualization::CGuestHostSocketForwarder> mp_HostSocketForwarder;
		umint mp_ConfigurationSequence = 0; /// Counts the configurations received from the host.

		TCVector<TCPromise<void>> mp_OnDataRootReady;
		bool mp_bDataRootReady = false;
		bool mp_bDataRootPreparing = false;
		bool mp_bAccountsRestored = false;
		bool mp_bAccountsChecked = false;

		TCMap<CStr, CStageReceive> mp_StageReceives;                 /// Active receives by stage ID. Releasing the finish callback aborts its pending receive.
		TCMap<CStr, TCUniquePointer<CSequencer>> mp_FilesSequencers; /// By lower case application name, as guest storage can ignore the case.

		CSequencer mp_AccountsSequencer{"AppManagerActor EnvironmentAgentAccounts"};
	};
}
