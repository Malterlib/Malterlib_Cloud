// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Cloud/AppManager>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/DistributedActorTrustManager>

namespace NMib::NCloud::NAppManager
{
	struct CEnvironmentInstanceConfig
	{
		CStr m_Name;
		CStr m_StorageDirectory;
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
	};

	struct CEnvironmentAgentParams
	{
		CStr m_Executable;
		NWeb::NHTTP::CUrl m_Address;
	};

	struct CPreparedEnvironment
	{
		CStr m_LaunchID; /// The agent registers with this launch ID.
	};

	struct CEnvironmentActor : public CActor
	{
		CEnvironmentActor(CEnvironmentActorOptions &&_Options);

		virtual TCFuture<CPreparedEnvironment> f_Prepare(CEnvironmentAgentParams _Agent) = 0;
		virtual TCFuture<void> f_Launch() = 0;
		TCFuture<void> f_AbortStart();

		TCFuture<void> f_StopInstance();
		TCFuture<void> f_ForceStop();

	protected:
		virtual void fp_AbortStart();
		virtual TCFuture<void> fp_StopInstance() = 0;
		virtual TCFuture<void> fp_ForceStop() = 0;

		CExceptionPointer fp_CheckStartAborted() const;

		CEnvironmentActorOptions const mp_Options;
		bool mp_bStartAborted = false;
	};
}
