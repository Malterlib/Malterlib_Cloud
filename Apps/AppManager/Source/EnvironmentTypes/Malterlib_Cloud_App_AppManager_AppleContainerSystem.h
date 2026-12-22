// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>

#ifdef DPlatformFamily_macOS

#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>

#include "../Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	struct CAppleContainerSystemActor : public NConcurrency::CActor
	{
		CAppleContainerSystemActor(NStr::CStr const &_AppRoot, NConcurrency::TCActor<CProcessLauncherActor> const &_Launcher);

		static void fs_ApplyLaunchEnvironment(NProcess::CProcessLaunchParams &_LaunchParams, NStr::CStr const &_AppRoot);

		NConcurrency::TCFuture<void> f_EnsureStarted(bool _bRemoveReplacedImages);
		NConcurrency::TCFuture<bool> f_IsStopped(NStr::CStr _LogName);

	private:
		struct CPrepared
		{
			NStr::CStr m_Error;
			NStr::CStr m_PlistFile;
			NStr::CStr m_Plist;
			bool m_bKernelInstalled = false;
		};

		static CPrepared fsp_Prepare(NStr::CStr const &_AppRoot);
		static NStr::CStr fsp_FindExecutable();
		static NStr::CStr fsp_KernelMarkerFile(NStr::CStr const &_AppRoot);
		static NStr::CStr fsp_ReadLogTail(NStr::CStr const &_AppRoot);

		NConcurrency::TCFuture<void> fp_Start(bool _bRemoveReplacedImages);
		NConcurrency::TCFuture<void> fp_UnloadService();
		NConcurrency::TCFuture<void> fp_UnloadHelpers();
		NConcurrency::TCFuture<void> fp_StartService(NStr::CStr _PlistFile);
		NConcurrency::TCFuture<void> fp_InstallKernel();
		NConcurrency::TCFuture<void> fp_RemoveReplacedImages();
		NConcurrency::TCFuture<NProcess::CProcessLaunchActor::CSimpleLaunchResult> fp_Launchctl(NContainer::TCVector<NStr::CStr> _Arguments, NStr::CStr _LogName);
		NProcess::CProcessLaunchActor::CSimpleLaunch fp_ContainerCommand(NContainer::TCVector<NStr::CStr> &&_Arguments, NStr::CStr const &_LogName) const;

		NStr::CStr mp_AppRoot;
		NConcurrency::TCActor<CProcessLauncherActor> mp_Launcher;
		NContainer::TCVector<NConcurrency::TCPromise<void>> mp_OnStarted;
		bool mp_bStarting = false;
		bool mp_bReady = false;
	};
}

#endif
