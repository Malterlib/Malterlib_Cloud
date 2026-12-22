// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>

#ifdef DPlatformFamily_macOS

#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>
#include <Mib/Virtualization/VirtualMachine>

namespace NMib::NCloud::NAppManager
{
	struct CVMWindowHostActor : public NVirtualization::CVirtualMachineActor
	{
		CVMWindowHostActor(CStr &&_ConfigPath, CStr &&_WorkingDirectory, CStr &&_LogName);

		TCFuture<void> f_Start() override;
		TCFuture<void> f_Stop() override;
		TCFuture<bool> f_WaitForStop(fp64 _TimeoutSeconds) override;
		TCFuture<void> f_ForceStop() override;
		TCFuture<NVirtualization::EVirtualMachineState> f_GetState() override;
		TCFuture<NVirtualization::EVirtualMachineCapability> f_GetCapabilities() override;
		TCFuture<CStr> f_GetGuestAddress() override;

	protected:
		TCFuture<void> fp_Destroy() override;

	private:
		CStr mp_ConfigPath;
		CStr mp_GuestAddress;
		CStr mp_WorkingDirectory;
		CStr mp_LogName;
		TCActor<NProcess::CProcessLaunchActor> mp_Launch;
		CActorSubscription mp_LaunchSubscription;
		TCFuture<void> mp_ExitFuture;        /// Resolves when the window host exits or cannot launch.
		NVirtualization::EVirtualMachineState mp_State = NVirtualization::EVirtualMachineState_Stopped;
		bool mp_bHostLaunchFinished = false; /// The window host failed to launch or exited and cannot be signalled.
		umint mp_nForceStops = 0;
	};

	TCFuture<CEJsonSorted> fg_HandleEnvironmentWindowRequest(CEJsonSorted _Params, CEJsonSorted _Request, NStorage::TCSharedPointer<CRunLoop> _pRunLoop);
	uint32 fg_RunVMWindowHost(CStr const &_ConfigPath);
}

#endif
