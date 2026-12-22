// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Cloud/AppManager>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/DistributedActorTrustManager>

#include "../Environment/Malterlib_Cloud_App_AppManager_EnvironmentSettings.h"

namespace NMib::NCloud::NAppManager
{
	struct CEnvironmentInstanceState
	{
		bool operator == (CEnvironmentInstanceState const &_Right) const = default;

		CStr m_ContainerFingerprint;               /// Launch settings of the last creation attempt. A mismatch requires recreation.
		CStr m_ContainerLaunchID;                  /// Fixed when the container is created and reused on restart.
		CStr m_ContainerRequestTicketMagic;        /// Fixed when the container is created and reused on restart.
		NContainer::TCSet<CStr> m_ContainerMounts; /// Mount sources recorded during container preparation for encryption close.
		CStr m_VMMACAddress;
		CStr m_VMAgentLaunchID;
		CStr m_VMAgentFingerprint;
	};

	struct CEnvironmentInstanceConfig
	{
		CStr m_Name;
		CEnvironmentSettings m_Settings;
		CEnvironmentInstanceState m_State;
		CStr m_StorageDirectory;
		CStr m_AgentSocketPath;
		CStr m_VMBundleDirectory;
	};

	struct CEnvironmentActorEvents
	{
		TCActorFunctorWeak<TCFuture<void> (CStr _Status, CAppManagerInterface::EStatusSeverity _Severity)> m_fOnStatus;
		TCActorFunctorWeak<TCFuture<void> (CStr _HostID)> m_fOnAgentHostID; /// The agent uses its connection ticket.
		TCActorFunctorWeak<TCFuture<void> (CStr _Error)> m_fOnExited;       /// The host process of the environment couldn't launch or exited.
	};

	struct CEnvironmentActorOptions
	{
		CEnvironmentInstanceConfig m_Config;
		CEnvironmentActorEvents m_Events;
		CStr m_RootDirectory;
		TCActor<CDistributedActorTrustManager> m_TrustManager;
		bool m_bLogLaunchesToStdErr = false;
		bool m_bVMWindow = false; /// Host the VM in a window if a graphical session is available.
	};

	struct CEnvironmentAgentParams
	{
		CStr m_Executable;
		NWeb::NHTTP::CUrl m_Address;
		CStr m_HostName; /// Host name for a guest.
	};

	struct CPreparedEnvironment
	{
		CEnvironmentInstanceState m_State;
		CStr m_LaunchID; /// The agent registers with this launch ID.
	};

	struct CEnvironmentAgentSetup
	{
		CEnvironmentInstanceState m_State;
		fp64 m_ConnectTimeout = 120.0;
		CStr m_ConnectTimeoutError = "Timed out waiting for the environment agent to connect";
	};

	struct CEnvironmentActor : public CActor
	{
		CEnvironmentActor(CEnvironmentActorOptions &&_Options);

		virtual TCFuture<CPreparedEnvironment> f_Prepare(CEnvironmentAgentParams _Agent) = 0;
		virtual TCFuture<void> f_Launch() = 0;
		virtual TCFuture<CEnvironmentAgentSetup> f_SetupAgent();
		virtual TCFuture<CStr> f_GetAgentLog();
		virtual TCFuture<void> f_SetAgentConnected(bool _bConnected);
		TCFuture<void> f_AbortStart();

		TCFuture<void> f_StopInstance(bool _bGuestShutsDown);
		TCFuture<void> f_ForceStop();

	protected:
		virtual void fp_AbortStart();
		virtual TCFuture<void> fp_StopInstance(bool _bGuestShutsDown) = 0;
		virtual TCFuture<void> fp_ForceStop() = 0;

		void fp_SetStatus(CStr const &_Status);
		CExceptionPointer fp_CheckStartAborted() const;

		CEnvironmentActorOptions const mp_Options;
		CEnvironmentInstanceState mp_State; /// What f_Prepare and f_SetupAgent return for the manager to save.
		bool mp_bStartAborted = false;
	};
}
