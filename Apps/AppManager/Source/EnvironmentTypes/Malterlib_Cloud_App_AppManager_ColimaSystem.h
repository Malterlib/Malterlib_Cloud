// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ActorFunctorWeak>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Process/ProcessLaunchActor>

#include "../Malterlib_Cloud_App_AppManager_ProcessLauncher.h"

namespace NMib::NCloud::NAppManager
{
	struct CColimaSizing
	{
		bool operator == (CColimaSizing const &_Right) const = default;

		uint32 m_CPUCount = 0; /// Zero selects the Colima default.
		uint64 m_MemoryMB = 0; /// Zero selects the Colima default.
		uint64 m_DiskGB = 0;   /// Zero keeps the disk size of the Colima profile.
	};

	struct CColimaEnvironmentDirectories
	{
		NStr::CStr m_StorageDirectory;
		NStr::CStr m_AgentDirectory;
		NStr::CStr m_DataDirectory;
	};

	struct CColimaConfig
	{
		NStr::CStr f_Fingerprint() const;
		void f_AddWritableMount(NStr::CStr const &_Path);

		NContainer::TCMap<NStr::CStr, bool> m_Mounts;            /// Maps the shared host paths to whether the shares are writable.
		NContainer::TCVector<CColimaEnvironmentDirectories> m_Environments;
		CColimaSizing m_Sizing;
		NContainer::TCMap<NStr::CStr, NStr::CStr> m_MountErrors; /// Per-environment mount errors. Excluded from the configuration fingerprint.
		NContainer::TCSet<NStr::CStr> m_RemovingEnvironments;    /// Environments being removed can use the current mount set. Excluded from the fingerprint.
	};

	struct CColimaDataVolume
	{
		NStr::CStr m_Name;
		NStr::CStr m_ImagePath; /// On the host, in a directory that the VM shares.
		NStr::CStr m_MountPath; /// In the VM.
	};

	struct CColimaSystemOptions
	{
		NStr::CStr m_AppRoot;
		NStr::CStr m_Executable;
		NStr::CStr m_User;
		NStr::CStr m_Group;
		NConcurrency::TCActor<CProcessLauncherActor> m_Launcher;

		/// /// Supplies the current configuration after the start has waited for existing uses.
		NConcurrency::TCActorFunctorWeak<NConcurrency::TCFuture<CColimaConfig> ()> m_fGetConfig;

		/// /// Stops the environments before VM restart. Release the returned subscription to schedule restoration.
		NConcurrency::TCActorFunctorWeak<NConcurrency::TCFuture<NConcurrency::CActorSubscription> (bool _bRunning)> m_fStopEnvironments;
	};

	struct CColimaSystemActor : public NConcurrency::CActor
	{
		CColimaSystemActor(CColimaSystemOptions &&_Options);

		static void fs_ApplyLaunchEnvironment(NProcess::CProcessLaunchParams &_LaunchParams, NStr::CStr const &_AppRoot);

		NConcurrency::TCFuture<NConcurrency::CActorSubscription> f_Use(CColimaConfig _Config, NStr::CStr _EnvironmentName, bool _bRefuseDuringSettingsBatch);
		NConcurrency::TCFuture<void> f_ForgetShares(CColimaConfig _Config);
		NConcurrency::TCFuture<void> f_CheckAtNextUse();
		NConcurrency::TCFuture<void> f_SetSettingsBatch(bool _bRunning);
		NConcurrency::TCFuture<bool> f_ContainersStopped();
		NConcurrency::TCFuture<bool> f_IsStopped(NStr::CStr _LogName);
		NConcurrency::TCFuture<void> f_PrepareDataVolume(CColimaDataVolume _Volume, uint64 _SizeGB, CColimaEnvironmentDirectories _Directories, NStr::CStr _LogName);
		NConcurrency::TCFuture<void> f_UnmountDataVolume(CColimaDataVolume _Volume, NStr::CStr _LogName);
		NConcurrency::TCFuture<void> f_BeginShutdown();

	private:
		using CLaunchResult = NProcess::CProcessLaunchActor::CSimpleLaunchResult;

		struct CPrepared
		{
			NStr::CStr m_Error;
			NStr::CStr m_Info;
			NStr::CStr m_Executable;
			NStr::CStr m_AppliedFingerprint;
		};

		static CPrepared fsp_Prepare(NStr::CStr const &_Executable, NStr::CStr const &_AppRoot, NStr::CStr const &_User, NStr::CStr const &_Group, CColimaConfig const &_Config);
		static NStr::CStr fsp_CreateAccount(NStr::CStr const &_AppRoot, NStr::CStr const &_User, NStr::CStr const &_Group);
		static void fsp_PrepareEnvironmentDirectories(CColimaEnvironmentDirectories const &_Directories, NStr::CStr const &_User, NStr::CStr const &_Group);
		static NStr::CStr fsp_FindExecutable(NStr::CStr const &_Executable);
		static NStr::CStr fsp_MarkerFile(NStr::CStr const &_AppRoot);
		static NContainer::TCVector<NStr::CStr> fsp_ScriptArguments(NStr::CStr const &_LockName, NStr::CStr const &_Script, NContainer::TCVector<NStr::CStr> const &_ScriptArguments);
		static NContainer::TCVector<NStr::CStr> fsp_StartArguments(CColimaConfig const &_Config);

		bool fp_ConfigApplied(NStr::CStr const &_EnvironmentName) const;
		NConcurrency::CActorSubscription fp_AddUse();
		NException::CExceptionPointer fp_CheckUseAllowed(bool _bRefuseDuringSettingsBatch) const;
		NConcurrency::TCFuture<NStorage::TCOptional<uint32>> fp_GetStatusExitCode(NStr::CStr _LogName);
		NConcurrency::TCFuture<NConcurrency::CActorSubscription> fp_Start(NStr::CStr _EnvironmentName, bool _bRefuseDuringSettingsBatch);
		NConcurrency::TCFuture<void> fp_ApplyConfig(CColimaConfig _Config, NStr::CStr _Executable, bool _bStop);
		NConcurrency::TCFuture<void> fp_StopVM(NStr::CStr _Executable);
		NConcurrency::TCFuture<void> fp_CheckHealth();
		NConcurrency::TCFuture<void> fp_RemoveReplacedImages();
		NConcurrency::TCFuture<void> fp_SaveMarker(NStr::CStr _Fingerprint);
		NConcurrency::TCFuture<void> fp_DeleteMarker();
		NProcess::CProcessLaunchActor::CSimpleLaunch fp_DockerCommand(NContainer::TCVector<NStr::CStr> &&_Arguments, NStr::CStr const &_LogName) const;
		NProcess::CProcessLaunchActor::CSimpleLaunch fp_ColimaCommand(NStr::CStr const &_Executable, NContainer::TCVector<NStr::CStr> &&_Arguments, NStr::CStr const &_LogName) const;
		NConcurrency::TCFuture<CLaunchResult> fp_RunSystemCommand(NStr::CStr _Executable, NContainer::TCVector<NStr::CStr> _Arguments);
		NConcurrency::TCFuture<CLaunchResult> fp_RunScript(NContainer::TCVector<NStr::CStr> _Arguments, NStr::CStr _LogName);
		NConcurrency::TCFuture<NStr::CStr> fp_FindExecutable();

		CColimaSystemOptions mp_Options;
		CColimaConfig mp_Config;
		NStr::CStr mp_AppliedFingerprint;
		umint mp_iSharesGeneration = 0;     // Generation that detects forgotten shares during startup.
		umint mp_nUses = 0;
		NContainer::TCVector<NConcurrency::TCPromise<void>> mp_OnStartEnded;
		NContainer::TCVector<NConcurrency::TCPromise<void>> mp_OnStartFailed;
		NContainer::TCVector<NConcurrency::TCPromise<void>> mp_OnUnused;
		bool mp_bReady = false;
		bool mp_bStarting = false;          // A start or restart is active, including time spent waiting for uses.
		bool mp_bRestarting = false;        // The restart has exclusive use. New uses wait.
		bool mp_bContainersStopped = false; // The VM is stopped or booting, so containers are down.
		bool mp_bSettingsBatch = false;
		bool mp_bShuttingDown = false;
	};
}
