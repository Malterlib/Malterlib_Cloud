// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAppManagerActor::CEnvironmentManager : public CActorInternal
	{
		CEnvironmentManager(CAppManagerActor *_pThis);

		TCFuture<void> f_StopEnvironmentsAtShutdown();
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
		TCFuture<void> f_RemoveEnvironment(CStr _Name, TCFunction<void (CStr const &_Info)> _fOnInfo, CCallingHostInfo _CallingHostInfo);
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
		bool f_EnvironmentStorageReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity);
		TCFuture<void> f_KillStaleAgents();
		void f_AutoStartEnvironmentsAtStartup();
		void f_AutoStartEnvironments();
		CStr f_CheckEnvironmentAcceptsApplications(CStr const &_Name);
		TCFuture<void> f_CheckEnvironmentAccess(CStr _Name, CCallingHostInfo _CallingHostInfo);
		TCFuture<void> f_EnsureEnvironmentStarted(TCSharedPointer<CEnvironment> _pEnvironment);
		auto f_RegisterAgentAppInterface
			(
				TCDistributedActorInterfaceWithID<CDistributedAppInterfaceClient> &o_ClientInterface
				, TCOptional<CStr> const &_LaunchID
				, CCallingHostInfo const &_CallingHostInfo
			)
			-> CActorSubscription
		;
		CEnvironmentInstanceConfig f_GetEnvironmentInstanceConfig(CEnvironment const &_Environment);
		void f_RestartEnvironmentsForAgentApplication(CStr const &_ApplicationName);
		TCFuture<void> f_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> f_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment> _pEnvironment, CStr _Status, CAppManagerInterface::EStatusSeverity _Severity);
		TCFuture<void> f_StopEnvironmentAfterAgentUpdates(TCSharedPointer<CEnvironment> _pEnvironment);
		void f_ForceStopEnvironments(TCFutureVector<void> &o_ForceStops);
		void f_CloseGuestWorkAtShutdown();
		void f_AbortStarts();
		TCFuture<void> f_DestroyInstances();
		TCFuture<void> f_StopLateEnvironmentLaunch(CStr _Name, TCSharedPointer<CEnvironment> _pEnvironment, CStr _ErrorDescription);
		TCFuture<void> f_OnEnvironmentAgentConnected(TCSharedPointer<CEnvironment> _pEnvironment, TCDistributedActorInterface<CAppManagerEnvironmentInterface> _Interface);
		void f_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void f_OnEnvironmentAgentLost(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error);
		TCFuture<void> f_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication);
		TCFuture<void> f_WaitForEnvironmentAgentConfiguration(TCSharedPointer<CEnvironment> _pEnvironment);
		void f_OnEnvironmentApplicationStateChange(TCSharedPointer<CEnvironment> const &_pEnvironment, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change);
		auto f_LaunchAppInEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CLaunchState> _pState)
			-> TCFuture<CAppLaunchResult>
		;

		TCMap<CStr, TCSharedPointer<CEnvironment>> m_Environments;

	private:
		struct CEnvironmentLaunchPreparation
		{
			TCVector<CStr> m_LowPortExecutables;
		};

		struct CSettingsChangeAccess
		{
			bool m_bRequestsAutoStart = false;
			bool m_bEnablesAutoStart = false; /// Permission for enabling automatic start was checked.
		};

		TCFuture<void> fp_StartEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_WaitForEnvironmentIdle(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<CEnvironmentLease> fp_CloseUpdateAdmissionWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StopEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_ForceStopGuestEnvironment(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StopEnvironmentAtShutdown(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_UpdateEnvironmentJson(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_WriteEnvironmentJson(CEnvironment const &_Environment);
		TCFuture<void> fp_RegisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_UnregisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment);
		TCSharedPointer<CApplication> fp_FindEnvironmentAgentApplication(CEnvironment const &_Environment);
		TCSharedPointer<CApplication> fp_FindInstalledOrAddingApplication(CStr const &_Application);
		static bool fsp_IsInDirectory(CStr const &_Path, CStr const &_Directory);
		CStr fp_GetEnvironmentAgentDirectory(CEnvironment const &_Environment);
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
		CExceptionPointer fp_CheckEnvironmentStartStillConnected(TCSharedPointer<CEnvironment> const &_pEnvironment);
		CExceptionPointer fp_CheckEnvironmentStartAborted(CEnvironment const &_Environment);
		TCFuture<void> fp_StartEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_PrepareEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_LaunchEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_WaitForEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_StopEnvironmentInstance(TCSharedPointer<CEnvironment> _pEnvironment);
		TCFuture<void> fp_DestroyEnvironmentActor(TCSharedPointer<CEnvironment> _pEnvironment);
		void fp_CreateEnvironmentActor(CEnvironment &_Environment);
		CEnvironmentActorEvents fp_GetEnvironmentActorEvents(CEnvironment const &_Environment);
		void fp_OnEnvironmentInstanceExited(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Error);
		CStr fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment);
		void fp_EndAutoStartDelayLater(TCSharedPointer<CEnvironment> const &_pEnvironment);
		void fp_StopEnvironmentAfterFailedStart(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Failure);
		TCFuture<void> fp_SetEnvironmentStoppedManually(TCSharedPointer<CEnvironment> _pEnvironment, bool _bStoppedManually);
		void fp_SendEnvironmentAgentConfig(CEnvironment &_Environment);
		TCFuture<void> fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_GetAgentDeploymentSettings(CEnvironment const &_Environment);
		TCFuture<CStr> fp_InstallEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment);
		CStr fp_CheckEnvironmentRemoval(CEnvironment const &_Environment);
		bool fp_LeaveLaunchToStop(CApplication &_Application);
		TCFuture<void> fp_WaitForPendingAppStop(TCSharedPointer<CApplication> _pApplication);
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

		CAppManagerActor *mp_pThis;
		TCSet<CStr> mp_RemovingEnvironmentNames; /// Names held after erasing their entries until removal exits. Permission cleanup can still be pending.
	};
}
