// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

namespace NMib::NCloud::NAppManager
{
	struct CAgentDeploymentSettings;

	struct CAppManagerActor::CEnvironmentAgentRole : public CActorInternal
	{
		CEnvironmentAgentRole(CAppManagerActor *_pThis, CAgentDeploymentSettings const &_Deployment);

		bool f_IsHostConnected() const;

		TCFuture<void> f_RegisterWithHost();
		void f_ForwardApplicationStateChange(CAppManagerEnvironmentInterface::CApplicationStateChange &&_Change);
		TCFuture<CStr> f_RequestApplicationConnectionTicket(CStr _LaunchID);
		TCFuture<void> f_ReportBusy();

		TCFuture<void> f_DestroyHostConnection();

	private:
		struct CInterface : public CAppManagerEnvironmentInterface
		{
			TCFuture<CAgentInfo> f_GetAgentInfo() override;
			TCFuture<CStr> f_LaunchApplication(CEnvironmentLaunch _Launch) override;
			TCFuture<uint32> f_StopApplication(CStr _Name) override;
			TCFuture<uint32> f_TerminateApplication(CStr _Name) override;
			TCFuture<void> f_RunScript(CEnvironmentScript _Script) override;
			TCFuture<void> f_ConfigureAgent(CAgentConfig _Config) override;

			DMibDelegatedActorImplementation(CAppManagerActor);
		};

#ifdef DPlatformFamily_Linux
		static void fsp_SetLowPortExecutableCapabilities(CStr const &_Directory, TCVector<CStr> const &_LowPortExecutables);
#endif

		TCFuture<void> fp_PrepareLaunch(TCSharedPointer<CApplication> _pApplication, TCVector<CStr> _LowPortExecutables);
		TCFuture<void> fp_RemoveFailedLaunch(TCSharedPointer<CApplication> _pApplication);
		TCFuture<uint32> fp_StopApplication(CStr _Name, bool _bTerminate);
		TCFuture<void> fp_RegisterWithHost(TCDistributedActor<CAppManagerEnvironmentHostInterface> _Host, CStr _LaunchID);

		CAppManagerActor *mp_pThis;

		CStr mp_HostID; /// The host ID of the AppManager that deployed the agent.

		TCDistributedActorInstance<CInterface> mp_Interface;
		TCTrustedActorSubscription<CAppManagerEnvironmentHostInterface> mp_HostActors;
		TCDistributedActor<CAppManagerEnvironmentHostInterface> mp_HostActor;
		CActorSubscription mp_HostRegistration;
		umint mp_ConfigurationSequence = 0; /// Counts the configurations received from the host.
	};
}
