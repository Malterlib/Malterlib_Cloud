// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CEnvironmentManager : public CActorInternal
	{
		enum class EEnvironmentStart : uint8
		{
			mc_UnlessStoppedManually
			, mc_EvenIfStoppedManually
		};

		CEnvironmentManager(CAppManagerActor *_pThis);

		TCFuture<void> f_StopEnvironmentsAtShutdown();
		bool f_ApplicationRunsInGuest(CApplication const &_Application);
		bool f_StopWaitsOnlyForGuests(CApplication const &_Application);
		void f_ReadEnvironmentsState();
		CAppManagerInterface::CEnvironmentInfo f_GetEnvironmentInfo(CEnvironment const &_Environment);
		auto f_AddEnvironment
			(
				CStr _Name
				, CEnvironmentSettings _Settings
				, EEnvironmentSetting _ChangedSettings
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;
		TCFuture<void> f_RemoveEnvironment(CStr _Name, bool _bDeleteApplicationData, TCFunction<void (CStr const &_Info)> _fOnInfo, CCallingHostInfo _CallingHostInfo);
		auto f_ChangeEnvironmentSettings
			(
				CStr _Name
				, CEnvironmentSettings _Settings
				, EEnvironmentSetting _ChangedSettings
				, TCFunction<void (CStr const &_Info)> _fOnInfo
				, CCallingHostInfo _CallingHostInfo
			)
			-> TCFuture<void>
		;
		TCFuture<void> f_StartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> f_StopEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> f_RestartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCSharedPointer<CEnvironment> f_EnvironmentFromHostID(CStr const &_HostID);
		TCSharedPointer<CApplication> f_GetEnvironmentParentApplication(CEnvironment const &_Environment);
		CStr f_GetEnvironmentStorageDirectory(CEnvironment const &_Environment);
		CStr f_FindApplicationWithAccount(CStr const &_Application);
		TCFuture<void> f_CheckApplicationDirectoryOwners(CStr _Application);
		CStr f_CheckEnvironmentApplicationAccount(CStr const &_Application, CApplicationSettings const &_NewSettings);
		CStr f_FindEnvironmentStoringDataInApplication(CStr const &_Application);
		CStr f_FindEnvironmentMountingEncryptedStorage(CApplication const &_Application);
		TCFuture<void> f_ReleaseNewEncryptedStorage(TCSharedPointer<CApplication> _pApplication);
		TCFuture<CStr> f_GetContainerID(TCSharedPointer<CEnvironment> _pEnvironment);
		bool f_EnvironmentStorageReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity);
		bool f_EnvironmentMountsReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity, CApplication const *_pOpeningEncryption = nullptr);
		CStr f_CheckEnvironmentStagingStorage(CEnvironment const &_Environment);
		TCFuture<void> f_KillStaleAgents();
		void f_AutoStartEnvironmentsAtStartup();
		void f_AutoStartEnvironments();
		CStr f_CheckEnvironmentAcceptsApplications(CStr const &_Name);
		TCFuture<void> f_CheckEnvironmentAccess(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> f_CheckEnvironmentRestartAccess(TCVector<CStr> _Names, CStr _Description, CCallingHostInfo _CallingHostInfo);
		auto f_RestartEnvironmentsForSettings(TCVector<TCSharedPointer<CEnvironment>> _Environments, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine, bool _bConnected)
			-> TCFuture<uint32>
		;
		TCFuture<void> f_EnsureEnvironmentStarted(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start = EEnvironmentStart::mc_UnlessStoppedManually);
		auto f_RegisterAgentAppInterface
			(
				TCDistributedActorInterfaceWithID<CDistributedAppInterfaceClient> &o_ClientInterface
				, TCOptional<CStr> const &_LaunchID
				, CCallingHostInfo const &_CallingHostInfo
			)
			-> CActorSubscription
		;
		TCFuture<NWeb::NHTTP::CUrl> f_EnsureEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr f_GetEnvironmentVMBundleDirectory(CEnvironment const &_Environment);
		CEnvironmentInstanceConfig f_GetEnvironmentInstanceConfig(CEnvironment const &_Environment);
		TCFuture<void> f_CreateEnvironmentDataDisks(TCSharedPointer<CEnvironment> _pEnvironment);
		void f_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName);
		TCFuture<void> f_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> f_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment> _pEnvironment, CStr _Status, CAppManagerInterface::EStatusSeverity _Severity);
		TCFuture<void> f_StopEnvironmentAfterAgentUpdates(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _GuestDeferralsEnd);
		void f_ForceStopEnvironments(TCFutureVector<void> &o_ForceStops);
		void f_EndColimaWaitsAtShutdown();
		void f_CloseGuestWorkAtShutdown();
		void f_AbortStarts();
		TCFuture<void> f_DestroyInstances();
		TCFuture<void> f_StopLateEnvironmentLaunch(CStr _Name, TCSharedPointer<CEnvironment> _pEnvironment, CStr _ErrorDescription);
		TCFuture<void> f_PullEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> f_OnEnvironmentAgentConnected(TCSharedPointer<CEnvironment> _pEnvironment, TCDistributedActorInterface<CAppManagerEnvironmentInterface> _Interface);
		void f_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void f_OnEnvironmentAgentLost(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error);
		TCFuture<void> f_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> f_WaitForEnvironmentAgentConfiguration(TCSharedPointer<CEnvironment> _pEnvironment);
		void f_OnEnvironmentApplicationStateChange(TCSharedPointer<CEnvironment> const &_pEnvironment, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change);
		CContainerRuntime f_GetContainerRuntime(CEnvironment const &_Environment);
		CStr f_GetContainerName(CEnvironment const &_Environment);
		bool f_UsesColimaSystem(TCSharedPointer<CEnvironment> const &_pEnvironment);
		bool f_EnvironmentWaitsForSettingsRestart(TCSharedPointer<CEnvironment> const &_pEnvironment);
		bool f_EnvironmentRefusesUpdate(TCSharedPointer<CEnvironment> const &_pEnvironment, umint _nStops);
		TCVector<CStr> f_RunningColimaEnvironmentNames(CStr const &_ExcludeName);
		void f_CreateContainerSystems();
		COnScopeExitShared f_BeginColimaSettingsBatch();
		auto f_LaunchAppInEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CLaunchState> _pState)
			-> TCFuture<CAppLaunchResult>
		;
		TCSharedPointer<CEnvironment> f_ApplicationRemoteStorageEnvironment(CApplication const &_Application);
		CStr f_CheckParentApplicationStorage(CApplicationSettings const &_Settings);
		CStr f_CheckApplicationEncryptionStorage(CApplication const &_Application);
		CStr f_FindApplicationSharingEnvironmentStorage(CStr const &_Name, CApplicationSettings const &_Settings);
		TCSharedPointer<CEnvironment> f_LaunchEnvironmentRemoteStorage(CStr const &_LaunchEnvironment);
		TCFuture<void> f_StageApplicationInEnvironment(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> f_RemoveApplicationEnvironmentStorage(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> f_StopEnvironmentAfterStorageRemoval(TCSharedPointer<CEnvironment> _pEnvironment, umint _nExplicitStarts);
		CStr f_CheckOpenEnvironmentWindow(CEnvironment const &_Environment, CStr const &_BundleDirectory);
		TCFuture<void> f_StopEnvironmentForWindow(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> f_EndEnvironmentWindowSession(TCSharedPointer<CEnvironment> _pEnvironment, bool _bWasStarted, bool _bWindowVMMayHaveRun);

		TCMap<CStr, TCSharedPointer<CEnvironment>> m_Environments;
		TCSet<CStr> m_CreatingVMImageBundles; /// Bundle paths reserved for image creation, stored in lowercase.
		CColimaSizing m_ColimaSizing;
		umint m_nColimaSettingsBatches = 0;
		bool m_bVMWindow = false;
		bool m_bChangingVMWindow = false;

	private:
		struct CEnvironmentLaunchPreparation
		{
			NWeb::NHTTP::CUrl m_InterfaceAddress;
			TCVector<CStr> m_LowPortExecutables;
		};

		struct CSettingsChangeAccess
		{
			CAppManagerInterface::EEnvironmentType m_QueriedType = CAppManagerInterface::EEnvironmentType_Container;
			bool m_bRequestsAutoStart = false;
			bool m_bEnablesAutoStart = false; /// Permission for enabling automatic start was checked.
		};

		TCFuture<bool> fp_RunEnvironmentDataDeletion(TCSharedPointer<CEnvironment> _pEnvironment, TCFunctionMovable<TCFuture<bool> ()> _fDelete);
		TCFuture<void> fp_StartEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start);
		auto fp_WaitForEnvironmentIdle
			(
				TCSharedPointer<CEnvironment> _pEnvironment
				, fp64 _GuestDeferralsEnd = fp64::fs_Inf()
				, bool _bOnlyWhileStarted = false
				, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure = nullptr
			)
			-> TCFuture<void>
		;
		auto fp_CloseUpdateAdmissionWhenIdle
			(
				TCSharedPointer<CEnvironment> _pEnvironment
				, fp64 _GuestDeferralsEnd
				, bool _bOnlyWhileStarted
				, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure
			)
			-> TCFuture<CEnvironmentLease>
		;
		TCFuture<void> fp_StopEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_ForceStopGuestEnvironment(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<CActorSubscription> fp_UseColimaSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch = false);
		TCFuture<void> fp_StopEnvironmentAtShutdown(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_UpdateEnvironmentJson(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_WriteEnvironmentJson(CEnvironment const &_Environment);
		TCFuture<void> fp_RegisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_UnregisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);
		TCSharedPointer<CApplication> fp_FindEnvironmentAgentApplication(CEnvironment const &_Environment);
		TCSharedPointer<CApplication> fp_FindAgentApplication(CStr const &_AgentApplication);
		TCVector<CStr> fp_AgentApplicationNames(CStr const &_AgentApplication);
		TCSharedPointer<CApplication> fp_FindInstalledOrAddingApplication(CStr const &_Application);
		static bool fsp_IsInDirectory(CStr const &_Path, CStr const &_Directory);
		CStr fp_GetEnvironmentAgentDirectory(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentDataDirectory(CEnvironment const &_Environment);
		TCFuture<bool> fp_DeleteEnvironmentStorage(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_CheckEnvironmentAccounts(CEnvironmentSettings const &_Settings);
		auto fp_CheckSettingsChangeAccess
			(
				CStr _Name
				, CEnvironmentSettings _Settings
				, EEnvironmentSetting _ChangedSettings
				, CCallingHostInfo _CallingHostInfo
				, CDistributedAppAuditor _Auditor
			)
			-> TCFuture<CSettingsChangeAccess>
		;
		CStr fp_CheckParentApplicationChange(CEnvironment const &_Environment);
		CStr fp_CheckNewParentApplication(CStr const &_ParentApplication);
		static EEnvironmentSetting fsp_VMBundleSettings(CEnvironmentSettings const &_Settings);
		auto fp_CheckSettingsChangeState(CEnvironment const &_Environment, CEnvironmentSettings const &_NewSettings, EEnvironmentSetting _ChangedSettings) -> CStr;
		bool fp_StopWaitsOnlyForGuests(CApplication const &_Application, TCSet<CApplication const *> &o_Visited);
		bool fp_EnvironmentUsesAgentSocket(CEnvironment const &_Environment);
		CAppManagerEnvironmentSocketDirectory fp_GetEnvironmentAgentSocketDirectory(CEnvironment const &_Environment);
		CStr fp_GetEnvironmentAgentSocketPath(CEnvironment const &_Environment);
		TCFuture<void> fp_RemoveEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment);
		CExceptionPointer fp_CheckEnvironmentStartStillConnected(TCSharedPointer<CEnvironment> const &_pEnvironment);
		CExceptionPointer fp_CheckEnvironmentStartAborted(CEnvironment const &_Environment);
		CExceptionPointer fp_CheckVMImageCreated(CEnvironment const &_Environment);
		TCFuture<void> fp_StartEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CActorSubscription> _pContainerSystemUse);
		TCFuture<CPreparedEnvironment> fp_PrepareEnvironmentActor(TCSharedPointer<CEnvironment> _pEnvironment, CEnvironmentAgentParams _Agent);
		TCFuture<void> fp_PrepareEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CActorSubscription> _pContainerSystemUse);
		TCFuture<void> fp_LaunchEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_WaitForEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _Timeout, CStr _TimeoutError);
		TCFuture<void> fp_StopEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment, bool _bGuestShutsDown);
		TCFuture<void> fp_DestroyEnvironmentActor(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_CreateEnvironmentActor(CEnvironment &_Environment);
		CEnvironmentActorEvents fp_GetEnvironmentActorEvents(CEnvironment const &_Environment);
		void fp_OnEnvironmentInstanceExited(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error);
		TCFuture<void> fp_SaveEnvironmentInstanceState(TCSharedPointer<CEnvironment> _pEnvironment, CEnvironmentInstanceState _State);
		CStr fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment);
		void fp_EndAutoStartDelayLater(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void fp_StopEnvironmentAfterFailedStart(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Failure);
		TCFuture<void> fp_SetEnvironmentStoppedManually(TCSharedPointer<CEnvironment> _pEnvironment, bool _bStoppedManually);
		CContainerOptions fp_GetContainerOptions(CEnvironment const &_Environment);
		CContainerDataOptions fp_GetContainerDataOptions(CEnvironment const &_Environment);
		CContainerEnvironmentOptions fp_GetContainerEnvironmentOptions(CEnvironment const &_Environment);
		TCActor<CContainerActor> fp_GetContainer(CEnvironment const &_Environment);
		bool fp_HasRecordedContainer(CEnvironment const &_Environment);
		TCFuture<bool> fp_DeleteContainerData(TCActor<CContainerDataActor> _Data);
		bool fp_RefusesDataDeletion();
		TCFuture<void> fp_StopEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_KillEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_SendEnvironmentAgentConfig(CEnvironment &_Environment);
		TCFuture<void> fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment, TCOptional<fp64> _GuestDeferralsEnd = {});
		CStr fp_GetAgentDeploymentSettings(CEnvironment const &_Environment);
		TCFuture<CStr> fp_InstallEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_GetEnvironmentHostName(CEnvironment const &_Environment, CStr &o_Error);
		TCFuture<NWeb::NHTTP::CUrl> fp_EnsureAgentSocketListen(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<CStr> fp_FindHostAddressForContainers(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_PrepareEnvironmentForStage(TCSharedPointerSupportWeak<CUpdateApplicationState> _pState, TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_CheckEnvironmentRemoval(CEnvironment const &_Environment, bool _bDeleteApplicationData);
		TCFuture<void> fp_DeleteRemovedEnvironmentData(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_CreateColimaSystem();
		CColimaConfig fp_GetColimaConfig();
		CColimaEnvironmentDirectories fp_GetColimaEnvironmentDirectories(CEnvironment const &_Environment);
		TCFuture<CActorSubscription> fp_StopColimaEnvironments(bool _bRunning);
		TCFuture<void> fp_WaitForColimaEnvironmentStops();
		void fp_RestartColimaEnvironments(TCVector<TCSharedPointer<CEnvironment>> const &_Environments);
		TCFuture<CActorSubscription> fp_EnsureContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch = false);
		bool fp_LeaveLaunchToStop(CApplication &_Application);
		TCFuture<void> fp_WaitForPendingAppStop(TCSharedPointer<CApplication> _pApplication);
		void fp_ClearStoppedEnvironmentApplications(TCSharedPointer<CEnvironment> const &_pEnvironment);
		TCFuture<void> fp_AbortEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment);
		CExceptionPointer fp_CheckNotStoppedManually(TCSharedPointer<CApplication> const &_pApplication, CEnvironment const &_Environment);
		auto fp_PrepareEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment) -> TCFuture<CEnvironmentLaunchPreparation>;
		auto fp_FindLowPortExecutablesToLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment) -> TCFuture<TCVector<CStr>>;
#ifdef DPlatformFamily_Linux
		static TCVector<CStr> fsp_FindInstalledLowPortExecutables(CStr const &_Directory, TCMap<CStr, CStr> const &_ToGrant);
#endif
		auto fp_MakeEnvironmentLaunch(CApplication &_Application, CEnvironment const &_Environment, CEnvironmentLaunchPreparation &&_Preparation)
			-> CAppManagerEnvironmentInterface::CEnvironmentLaunch
		;
		auto fp_WaitForEnvironmentLaunchedApplication(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CLaunchState> _pState)
			-> TCFuture<CAppLaunchResult>
		;
		bool fp_EnvironmentUsesRemoteStorage(CEnvironment const &_Environment);
		CStr fp_FindEnvironmentSharingVMImage(CStr const &_Name, CEnvironmentSettings const &_Settings);
		static CStr fsp_CheckPullRuntime(CEnvironment const &_Environment, CEnvironmentSettings const &_PullSettings);
		CStr fp_CheckEnvironmentPull(TCSharedPointer<CEnvironment> const &_pEnvironment, CEnvironmentSettings const &_PullSettings);
		auto fp_ReplaceContainerAfterPull(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _GuestDeferralsEnd, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure) -> TCFuture<void>;
		TCFuture<bool> fp_EnvironmentDataVolumeExists(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_RemoveEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment);

		CAppManagerActor *mp_pThis;
		TCSet<CStr> mp_RemovingEnvironmentNames; /// Names held after erasing their entries until removal exits. Permission cleanup can still be pending.
#ifdef DPlatformFamily_macOS
		TCActor<CAppleContainerSystemActor> mp_AppleContainerSystem; // Set for the Apple container API service managed by a root AppManager.
#endif
		TCActor<CColimaSystemActor> mp_ColimaSystem; /// Set on macOS.
	};
}
