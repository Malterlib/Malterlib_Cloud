// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>
#include <Mib/Process/Platform>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_ColimaSystem.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		constexpr ch8 const gc_ColimaVMRunLockedScript[] =
			{
#embed "../Scripts/ColimaVM_RunLocked.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_ColimaVMPrepareDataVolumeScript[] =
			{
#embed "../Scripts/ColimaVM_PrepareDataVolume.sh"
				, '\0'
			}
		;

		constexpr ch8 const gc_ColimaVMUnmountDataVolumeScript[] =
			{
#embed "../Scripts/ColimaVM_UnmountDataVolume.sh"
				, '\0'
			}
		;
	}

	CStr CColimaConfig::f_Fingerprint() const
	{
		CStr Fingerprint;
		for (auto &bWritable : m_Mounts)
			Fingerprint += "{}{}\n"_f << m_Mounts.fs_GetKey(bWritable) << (bWritable ? ":w" : "");
		Fingerprint += "CPUCount={}\n"_f << m_Sizing.m_CPUCount;
		Fingerprint += "MemoryMB={}\n"_f << m_Sizing.m_MemoryMB;
		Fingerprint += "DiskGB={}\n"_f << m_Sizing.m_DiskGB;

		return Fingerprint;
	}

	// Combine nested writable shares because the outer share already covers the inner path and Colima rejects overlapping mounts.
	void CColimaConfig::f_AddWritableMount(CStr const &_Path)
	{
		CStr Path = _Path;
		while (Path.f_GetLen() > 1 && Path.f_EndsWith("/"))
			Path = Path.f_Left(Path.f_GetLen() - 1);

		TCVector<CStr> Contained;
		for (auto &bWritable : m_Mounts)
		{
			CStr const &Mount = m_Mounts.fs_GetKey(bWritable);
			if (bWritable && Path.f_StartsWith(Mount + "/"))
				return;

			if (Mount.f_StartsWith(Path + "/"))
				Contained.f_Insert(Mount);
		}

		for (auto &Mount : Contained)
			m_Mounts.f_Remove(Mount);

		m_Mounts[Path] = true;
	}

	CColimaSystemActor::CColimaSystemActor(CColimaSystemOptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	// Point Colima and Docker at the managed VM's storage and endpoint instead of relying on the caller's default context.
	void CColimaSystemActor::fs_ApplyLaunchEnvironment(CProcessLaunchParams &_LaunchParams, CStr const &_AppRoot)
	{
		_LaunchParams.m_Environment["COLIMA_HOME"] = _AppRoot / "colima";
		_LaunchParams.m_Environment["DOCKER_CONFIG"] = _AppRoot / "docker";
		_LaunchParams.m_Environment["DOCKER_HOST"] = "unix://" + (_AppRoot / "colima" / "default" / "docker.sock");
		_LaunchParams.m_Environment["HOME"] = _AppRoot / "home";

		_LaunchParams.m_Environment["PATH"] = CProcessLauncherActor::fs_PathWithLocalTools(fg_GetSys()->f_GetEnvironmentVariable("PATH"));
	}

	// A VM restart waits for active runtime uses. Do not acquire another use from its stop pass.
	TCFuture<CActorSubscription> CColimaSystemActor::f_Use(CColimaConfig _Config, CStr _EnvironmentName, bool _bRefuseDuringSettingsBatch)
	{
		mp_Config = fg_Move(_Config);

		// Reread configuration after waiting because the start may have applied different settings and newer requests can have arrived.
		while (true)
		{
			if (auto pException = fp_CheckUseAllowed(_bRefuseDuringSettingsBatch))
				co_return pException;

			if (auto *pError = mp_Config.m_MountErrors.f_FindEqual(_EnvironmentName))
				co_return DMibErrorInstance(*pError);

			if (!mp_bRestarting && fp_ConfigApplied(_EnvironmentName))
				co_return fp_AddUse();

			if (!mp_bStarting)
				break;

			co_await mp_OnStartEnded.f_Insert().f_Future();
			mp_Config = co_await mp_Options.m_fGetConfig();
		}

		auto Result = co_await fp_Start(_EnvironmentName, _bRefuseDuringSettingsBatch).f_Wrap();
		if (!Result)
		{
			auto OnStartFailed = fg_Move(mp_OnStartFailed);
			for (auto &Promise : OnStartFailed)
				Promise.f_SetException(Result.f_GetException());
		}

		co_return fg_Move(Result);
	}

	// Invalidate the applied configuration before removing backing storage. The live shares can remain until the VM restarts.
	TCFuture<void> CColimaSystemActor::f_ForgetShares(CColimaConfig _Config)
	{
		mp_Config = fg_Move(_Config);
		++mp_iSharesGeneration;
		mp_AppliedFingerprint.f_Clear();

		co_return co_await fp_DeleteMarker();
	}

	// Recheck the VM on the next use after an agent disconnects because the VM may have exited.
	TCFuture<void> CColimaSystemActor::f_CheckAtNextUse()
	{
		mp_bReady = false;

		co_return {};
	}

	// Refuse opted-in uses during a settings batch. Such a use could restart the VM before the batch finishes its stop pass.
	TCFuture<void> CColimaSystemActor::f_SetSettingsBatch(bool _bRunning)
	{
		mp_bSettingsBatch = _bRunning;

		co_return {};
	}

	// While a restart has the VM down or booting, container commands can be unavailable and a stop can treat containers as down.
	TCFuture<bool> CColimaSystemActor::f_ContainersStopped()
	{
		co_return mp_bContainersStopped;
	}

	// A completed nonzero status is treated as stopped. A command that could not complete leaves the state unknown.
	TCFuture<bool> CColimaSystemActor::f_IsStopped(CStr _LogName)
	{
		auto ExitCode = co_await fp_GetStatusExitCode(_LogName);

		co_return ExitCode && *ExitCode != 0;
	}

	TCFuture<TCOptional<uint32>> CColimaSystemActor::fp_GetStatusExitCode(CStr _LogName)
	{
		auto Executable = co_await fp_FindExecutable().f_Wrap();
		if (!Executable)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Could not determine whether the Colima VM is running. {}", Executable.f_GetExceptionStr());

			co_return {};
		}

		auto Status = co_await mp_Options.m_Launcher
			(
				&CProcessLauncherActor::f_LaunchShortCommand
				, fp_ColimaCommand(*Executable, fg_CreateVector<CStr>("status"), _LogName)
				, CProcessLauncherActor::mc_ShortCommandTimeout
			)
			.f_Wrap()
		;

		if (!Status)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Could not determine whether the Colima VM is running. {}", Status.f_GetExceptionStr());

			co_return {};
		}

		co_return Status->m_ExitCode;
	}

	// The Colima VM accesses the backing file in host storage through virtiofs and loop-mounts the image inside the guest. Hold a
	// runtime use during preparation.
	TCFuture<void> CColimaSystemActor::f_PrepareDataVolume(CColimaDataVolume _Volume, uint64 _SizeGB, CColimaEnvironmentDirectories _Directories, CStr _LogName)
	{
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [Directories = fg_Move(_Directories), User = mp_Options.m_User, Group = mp_Options.m_Group]()
						{
							fsp_PrepareEnvironmentDirectories(Directories, User, Group);
						}
					)
					% "Failed to prepare the data directory for the colima user"
				)
			;
		}

		CStr InstallLockSeconds = CStr::fs_ToStr((CProcessLauncherActor::mc_ShortCommandTimeout * 10.0).f_ToIntRoundTowardZero());

		auto Result = co_await fp_RunScript
			(
				fsp_ScriptArguments
				(
					_Volume.m_Name
					, gc_ColimaVMPrepareDataVolumeScript
					, fg_CreateVector<CStr>(_Volume.m_ImagePath, _Volume.m_MountPath, InstallLockSeconds, CStr::fs_ToStr(_SizeGB))
				)
				, _LogName
			)
			.f_Wrap()
		;
		if (!Result)
			co_return DMibErrorInstance("Failed to prepare the data volume image '{}': {}"_f << _Volume.m_ImagePath << Result.f_GetExceptionStr());

		if (Result->m_ExitCode != 0)
		{
			co_return DMibErrorInstance
				(
					"Preparing the data volume image '{}' failed with status {}: {}"_f << _Volume.m_ImagePath << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim())
				)
			;
		}

		co_return {};
	}

	// Unmount the volume before removing its backing file so a later environment cannot inherit the old mount. A stopped VM has no mount to
	// release.
	TCFuture<void> CColimaSystemActor::f_UnmountDataVolume(CColimaDataVolume _Volume, CStr _LogName)
	{
		auto Result = co_await fp_RunScript(fsp_ScriptArguments(_Volume.m_Name, gc_ColimaVMUnmountDataVolumeScript, fg_CreateVector<CStr>(_Volume.m_MountPath)), _LogName).f_Wrap();

		if (Result && Result->m_ExitCode == 0)
			co_return {};

		CStr Error = Result ? CStr(Result->f_GetCombinedOut().f_Trim()) : Result.f_GetExceptionStr();

		if (mp_bShuttingDown)
			co_return DMibErrorInstance("The AppManager is shutting down: {}"_f << Error);

		if (Result && Result->f_GetStdOut().f_Find("MalterlibDataVolumeStillMounted") >= 0)
			co_return DMibErrorInstance("Keeping data volume image '{}' because it is still mounted in the Colima VM. {}"_f << _Volume.m_ImagePath << Error);

		// Keep the image when the status confirms that the VM is running. An unavailable status falls through and permits deletion even
		// though the VM's state is uncertain.
		auto StatusExitCode = co_await fp_GetStatusExitCode(_LogName + "Status");
		if (StatusExitCode && *StatusExitCode == 0)
			co_return DMibErrorInstance("Keeping data volume image '{}' because the running Colima VM could not unmount it. {}"_f << _Volume.m_ImagePath << Error);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Could not unmount data volume image '{}' or confirm that the Colima VM is running. {}", _Volume.m_ImagePath, Error);

		co_return {};
	}

	TCFuture<void> CColimaSystemActor::f_BeginShutdown()
	{
		mp_bShuttingDown = true;

		auto OnUnused = fg_Move(mp_OnUnused);
		for (auto &Promise : OnUnused)
			Promise.f_SetException(DMibErrorInstance("The AppManager is shutting down"));

		auto OnStartEnded = fg_Move(mp_OnStartEnded);
		for (auto &Promise : OnStartEnded)
			Promise.f_SetException(DMibErrorInstance("The AppManager is shutting down"));

		co_return {};
	}

	bool CColimaSystemActor::fp_ConfigApplied(CStr const &_EnvironmentName) const
	{
		return mp_bReady && (mp_Config.m_RemovingEnvironments.f_FindEqual(_EnvironmentName) || mp_AppliedFingerprint == mp_Config.f_Fingerprint());
	}

	CActorSubscription CColimaSystemActor::fp_AddUse()
	{
		++mp_nUses;

		return g_ActorSubscription / [this]
			{
				if (--mp_nUses)
					return;

				auto OnUnused = fg_Move(mp_OnUnused);
				for (auto &Promise : OnUnused)
					Promise.f_SetResult();
			}
		;
	}

	CExceptionPointer CColimaSystemActor::fp_CheckUseAllowed(bool _bRefuseDuringSettingsBatch) const
	{
		if (mp_bShuttingDown)
			return DMibErrorInstance("The AppManager is shutting down").f_ExceptionPointer();

		if (mp_bSettingsBatch && _bRefuseDuringSettingsBatch)
			return DMibErrorInstance("The colima settings are being applied").f_ExceptionPointer();

		return nullptr;
	}

	TCFuture<CActorSubscription> CColimaSystemActor::fp_Start(CStr _EnvironmentName, bool _bRefuseDuringSettingsBatch)
	{
		mp_bStarting = true;

		bool bReady = false;
		bool bRefusedUnchanged = false; // The VM is as it was, so the waiters try again.
		auto Cleanup = g_OnScopeExit / [&, this]
			{
				mp_bStarting = false;
				mp_bRestarting = false;
				if (!bRefusedUnchanged)
				{
					mp_bContainersStopped = false;
					mp_bReady = bReady;
				}

				auto OnStartEnded = fg_Move(mp_OnStartEnded);
				for (auto &Promise : OnStartEnded)
				{
					if (bReady || bRefusedUnchanged)
						Promise.f_SetResult();
					else
						mp_OnStartFailed.f_Insert(fg_Move(Promise));
				}
			}
		;

		// Continue serving uses that match the running configuration while waiting to restart. Read the configuration again after those uses
		// drain so this restart includes changes that arrived during the wait.
		while (!mp_bShuttingDown)
		{
			while (mp_nUses && !mp_bShuttingDown)
				co_await mp_OnUnused.f_Insert().f_Future();

			mp_Config = co_await mp_Options.m_fGetConfig();

			if (!mp_nUses)
				break;
		}

		if (auto *pError = mp_Config.m_MountErrors.f_FindEqual(_EnvironmentName))
		{
			bRefusedUnchanged = true;
			co_return DMibErrorInstance(*pError);
		}

		if (auto pException = fp_CheckUseAllowed(_bRefuseDuringSettingsBatch))
		{
			bRefusedUnchanged = true;
			co_return pException;
		}

		if (fp_ConfigApplied(_EnvironmentName))
		{
			bReady = true;
			co_return fp_AddUse();
		}

		mp_bRestarting = true;

		CColimaConfig Config = mp_Config;
		CStr Fingerprint = Config.f_Fingerprint();
		umint iSharesGeneration = mp_iSharesGeneration;

		CPrepared Prepared;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Prepared = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [Executable = mp_Options.m_Executable, AppRoot = mp_Options.m_AppRoot, User = mp_Options.m_User, Group = mp_Options.m_Group, Config]()
					{
						return fsp_Prepare(Executable, AppRoot, User, Group, Config);
					}
				)
			;
		}

		if (!Prepared.m_Error.f_IsEmpty())
			co_return DMibErrorInstance("Failed to start the AppManager colima system: {}"_f << Prepared.m_Error);

		if (!Prepared.m_Info.f_IsEmpty())
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", CStr(Prepared.m_Info.f_Trim()));

		auto Status = co_await fp_RunSystemCommand(Prepared.m_Executable, fg_CreateVector<CStr>("status")).f_Wrap();
		bool bRunning = Status && Status->m_ExitCode == 0;

		// Preserve the running mount configuration for a removal that began while status was checked. A later use can apply the pending
		// configuration and trigger the shared restart.
		if (bRunning && Prepared.m_AppliedFingerprint != Fingerprint)
		{
			CColimaConfig LatestConfig = co_await mp_Options.m_fGetConfig();
			if (LatestConfig.m_RemovingEnvironments.f_FindEqual(_EnvironmentName))
				Fingerprint = Prepared.m_AppliedFingerprint;
		}

		// Retain the restoration subscription through restart so the stopped environments are reconsidered even on failure.
		CActorSubscription StoppedEnvironments;
		if (!bRunning || Prepared.m_AppliedFingerprint != Fingerprint)
		{
			bool bStop = bRunning || Prepared.m_AppliedFingerprint != Fingerprint;
			StoppedEnvironments = co_await mp_Options.m_fStopEnvironments(bStop);

			co_await fp_ApplyConfig(fg_Move(Config), Prepared.m_Executable, bStop);

			// Clear the marker again if another operation forgot shares while the VM was starting, so a later use can recheck the applied
			// configuration.
			if (iSharesGeneration != mp_iSharesGeneration)
				co_await fp_DeleteMarker().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to reset the colima configuration state");
		}

		co_await fp_CheckHealth();
		co_await fp_RemoveReplacedImages();

		if (iSharesGeneration == mp_iSharesGeneration)
			mp_AppliedFingerprint = Fingerprint;

		bReady = true;

		co_return fp_AddUse();
	}

	// Stop the old VM before starting with new settings because a running VM can accept the start without applying them. Environment starts
	// wait for this step. A concurrent stop can see the runtime go offline.
	TCFuture<void> CColimaSystemActor::fp_ApplyConfig(CColimaConfig _Config, CStr _Executable, bool _bStop)
	{
		if (_bStop)
			co_await fp_StopVM(_Executable);

		mp_bContainersStopped = true;

		// Delete the old marker before booting so an interrupted start cannot make the next use trust settings the VM no longer has.
		co_await fp_DeleteMarker();

		auto Result = co_await fp_RunSystemCommand(_Executable, fsp_StartArguments(_Config)).f_Wrap();
		if (!Result)
			co_return DMibErrorInstance("Failed to start the AppManager colima system: {}"_f << Result.f_GetExceptionStr());

		if (Result->m_ExitCode != 0)
			co_return DMibErrorInstance("Starting the AppManager colima system failed with status {}: {}"_f << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim()));

		co_return co_await fp_SaveMarker(_Config.f_Fingerprint());
	}

	TCFuture<void> CColimaSystemActor::fp_StopVM(CStr _Executable)
	{
		auto Result = co_await fp_RunSystemCommand(_Executable, fg_CreateVector<CStr>("stop")).f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return {};

		CStr Error = Result ? CStr("status {}: {}"_f << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim())) : Result.f_GetExceptionStr();

		auto Status = co_await fp_RunSystemCommand(_Executable, fg_CreateVector<CStr>("status")).f_Wrap();
		if (!Status || Status->m_ExitCode == 0)
			co_return DMibErrorInstance("Failed to stop the AppManager colima system to change its configuration: {}"_f << Error);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "colima stop failed, but the machine stopped: {}", Error);

		co_return {};
	}

	TCFuture<void> CColimaSystemActor::fp_CheckHealth()
	{
		constexpr umint c_nAttempts = 6;

		CStr LastError;
		for (umint iAttempt = 0; iAttempt < c_nAttempts; ++iAttempt)
		{
			if (iAttempt != 0)
				co_await fg_Timeout(2.0);

			if (mp_bShuttingDown)
				co_return DMibErrorInstance("The AppManager is shutting down");

			auto Result = co_await mp_Options.m_Launcher
				(
					&CProcessLauncherActor::f_LaunchShortCommand
					, fp_DockerCommand(fg_CreateVector<CStr>("ps"), "Colima/HealthCheck")
					, CProcessLauncherActor::mc_ShortCommandTimeout
				)
				.f_Wrap()
			;

			if (Result)
				co_return {};

			LastError = Result.f_GetExceptionStr();
		}

		co_return DMibErrorInstance("The Docker health check for the Colima VM failed. {}"_f << LastError);
	}

	TCFuture<void> CColimaSystemActor::fp_RemoveReplacedImages()
	{
		co_await mp_Options.m_Launcher
			(
				&CProcessLauncherActor::f_LaunchShortCommand
				, fp_DockerCommand(fg_CreateVector<CStr>("image", "prune", "--force"), "Colima/ImagePrune")
				, CProcessLauncherActor::mc_ShortCommandTimeout
			)
			.f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to remove the replaced images in the colima virtual machine")
		;

		co_return {};
	}

	CProcessLaunchActor::CSimpleLaunch CColimaSystemActor::fp_DockerCommand(TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("docker", fg_Move(_Arguments), mp_Options.m_AppRoot, {});
		LaunchParams.m_bAllowExecutableLocate = true;
		LaunchParams.m_bMergeEnvironment = true;
		fs_ApplyLaunchEnvironment(LaunchParams, mp_Options.m_AppRoot);

		CProcessLaunchActor::CSimpleLaunch Launch(fg_Move(LaunchParams), CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode);
		Launch.m_LogName = _LogName;

		return Launch;
	}

	TCFuture<void> CColimaSystemActor::fp_SaveMarker(CStr _Fingerprint)
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [MarkerFile = fsp_MarkerFile(mp_Options.m_AppRoot), _Fingerprint]()
					{
						CFile::fs_WriteStringToFile(MarkerFile, _Fingerprint);
					}
				)
				% "Failed to save the colima configuration state"
			)
		;

		co_return {};
	}

	TCFuture<void> CColimaSystemActor::fp_DeleteMarker()
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [MarkerFile = fsp_MarkerFile(mp_Options.m_AppRoot)]()
					{
						if (CFile::fs_FileExists(MarkerFile))
							CFile::fs_DeleteFile(MarkerFile);
					}
				)
				% "Failed to reset the colima configuration state"
			)
		;

		co_return {};
	}

	CProcessLaunchActor::CSimpleLaunch CColimaSystemActor::fp_ColimaCommand(CStr const &_Executable, TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable(_Executable, fg_Move(_Arguments), mp_Options.m_AppRoot, {});
		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_RunAsUser = mp_Options.m_User;
		LaunchParams.m_RunAsGroup = mp_Options.m_Group;
		fs_ApplyLaunchEnvironment(LaunchParams, mp_Options.m_AppRoot);

		CProcessLaunchActor::CSimpleLaunch Launch(fg_Move(LaunchParams), CProcessLaunchActor::ESimpleLaunchFlag_None);
		Launch.m_LogName = _LogName;

		return Launch;
	}

	auto CColimaSystemActor::fp_RunSystemCommand(CStr _Executable, TCVector<CStr> _Arguments) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fp_ColimaCommand(_Executable, fg_Move(_Arguments), "Colima/System"));
	}

	auto CColimaSystemActor::fp_RunScript(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CLaunchResult>
	{
		CStr Executable = co_await fp_FindExecutable();

		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fp_ColimaCommand(Executable, fg_Move(_Arguments), _LogName));
	}

	TCFuture<CStr> CColimaSystemActor::fp_FindExecutable()
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		CStr Executable = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [Executable = mp_Options.m_Executable]()
				{
					return fsp_FindExecutable(Executable);
				}
			)
		;

		if (Executable.f_IsEmpty())
			co_return DMibErrorInstance("The colima CLI was not found");

		co_return fg_Move(Executable);
	}

	auto CColimaSystemActor::fsp_Prepare(CStr const &_Executable, CStr const &_AppRoot, CStr const &_User, CStr const &_Group, CColimaConfig const &_Config) -> CPrepared
	{
		CPrepared Prepared;

		Prepared.m_Executable = fsp_FindExecutable(_Executable);
		if (Prepared.m_Executable.f_IsEmpty())
		{
			Prepared.m_Error = "The colima CLI was not found";
			return Prepared;
		}

		CFile::fs_CreateDirectory(_AppRoot);
		CFile::fs_CreateDirectory(_AppRoot / "colima");
		CFile::fs_CreateDirectory(_AppRoot / "docker");
		CFile::fs_CreateDirectory(_AppRoot / "home");

		if (CStr MarkerFile = fsp_MarkerFile(_AppRoot); CFile::fs_FileExists(MarkerFile))
			Prepared.m_AppliedFingerprint = CFile::fs_ReadStringFromFile(MarkerFile);

		if (!_User.f_IsEmpty())
			Prepared.m_Info = fsp_CreateAccount(_AppRoot, _User, _Group);

		for (auto &Directories : _Config.m_Environments)
			fsp_PrepareEnvironmentDirectories(Directories, _User, _Group);

		// Reject missing mount directories during preparation so a bad mount path leaves the running VM and its environments in place.
		for (auto &bWritable : _Config.m_Mounts)
		{
			CStr const &Path = _Config.m_Mounts.fs_GetKey(bWritable);
			if (!CFile::fs_FileExists(Path, EFileAttrib_Directory))
			{
				Prepared.m_Error = "AppManager requires the Colima mount source '{}' to be an existing directory"_f << Path;
				return Prepared;
			}
		}

		return Prepared;
	}

	CStr CColimaSystemActor::fsp_CreateAccount(CStr const &_AppRoot, CStr const &_User, CStr const &_Group)
	{
		CStr Info;

		CStr GroupID;
		if (!NSys::fg_UserManagement_GroupExists(_Group, GroupID))
		{
			NSys::fg_UserManagement_CreateGroup(_Group, GroupID);
			Info += "Created group '{}' with resulting group ID: {}\n"_f << _Group << GroupID;
		}

		CStr UserID;
		if (!NSys::fg_UserManagement_UserExists(_User, UserID))
		{
			NSys::fg_UserManagement_CreateUser(_Group, _User, "", _User, _AppRoot / "home", UserID, NSys::EUserManagementCreateUserFlag_None);
			Info += "Created user '{}' with resulting user ID: {}\n"_f << _User << UserID;
		}

		if (CFile::fs_GetOwner(_AppRoot) != _User)
			CFile::fs_SetOwnerAndGroupRecursive(_AppRoot, _User, _Group);

		return Info;
	}

	// Create and prepare the environment directories on a blocking actor. Set directory permissions for traversal and access. Limit ownership changes to the
	// data directory itself because the VM can create links below it.
	void CColimaSystemActor::fsp_PrepareEnvironmentDirectories(CColimaEnvironmentDirectories const &_Directories, CStr const &_User, CStr const &_Group)
	{
		if (!CFile::fs_FileExists(_Directories.m_AgentDirectory, EFileAttrib_Directory))
		{
			CFile::fs_CreateDirectory(_Directories.m_AgentDirectory);
			CFile::fs_SetAttributes
				(
					_Directories.m_AgentDirectory
					, EFileAttrib_UnixAttributesValid
					| EFileAttrib_UserRead
					| EFileAttrib_UserWrite
					| EFileAttrib_UserExecute
					| EFileAttrib_GroupRead
					| EFileAttrib_GroupExecute
					| EFileAttrib_EveryoneRead
					| EFileAttrib_EveryoneExecute
				)
			;
		}

		// Keep the data directory private while allowing the Colima account to traverse the environment storage directory.
		if (!CFile::fs_FileExists(_Directories.m_DataDirectory, EFileAttrib_Directory))
			CFile::fs_CreateDirectory(_Directories.m_DataDirectory);
		CFile::fs_SetAttributes(_Directories.m_DataDirectory, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

		if (_User.f_IsEmpty())
			return;

		CFile::fs_SetAttributes
			(
				_Directories.m_StorageDirectory
				, (CFile::fs_GetAttributes(_Directories.m_StorageDirectory) & ~EFileAttrib_Directory) | EFileAttrib_UnixAttributesValid | EFileAttrib_EveryoneExecute
			)
		;

		CFile::fs_SetOwner(_Directories.m_DataDirectory, _User);
		if (!_Group.f_IsEmpty())
			CFile::fs_SetGroup(_Directories.m_DataDirectory, _Group);
	}

	CStr CColimaSystemActor::fsp_FindExecutable(CStr const &_Executable)
	{
		if (!_Executable.f_IsEmpty())
			return _Executable;

		for (auto &Candidate : {CStr("/usr/local/bin/colima"), CStr("/opt/homebrew/bin/colima")})
		{
			if (CFile::fs_FileExists(Candidate))
				return Candidate;
		}

		CStr Found = NProcess::NPlatform::fg_FindExecutable("colima");

		return CFile::fs_IsPathAbsolute(Found) ? Found : CStr();
	}

	CStr CColimaSystemActor::fsp_MarkerFile(CStr const &_AppRoot)
	{
		return _AppRoot / ".MalterlibColimaConfig";
	}

	// Run scripts inside the VM under a per-volume lock. Stopping a host client can leave its script running, so serialize retries and wait
	// for earlier work to stop before modifying the same storage.
	TCVector<CStr> CColimaSystemActor::fsp_ScriptArguments(CStr const &_LockName, CStr const &_Script, TCVector<CStr> const &_ScriptArguments)
	{
		constexpr fp64 c_LockTimeout = CProcessLauncherActor::mc_ShortCommandTimeout;

		TCVector<CStr> Arguments = fg_CreateVector<CStr>
			(
				"ssh"
				, "--"
				, "sudo"
				, "setsid"
				, "-w"
				, "/bin/sh"
				, "-c"
				, gc_ColimaVMRunLockedScript
				, "/bin/sh"
				, "/run/malterlib-{}.lock"_f << _LockName
				, CStr::fs_ToStr((c_LockTimeout * 10.0).f_ToIntRoundTowardZero())
				, CStr::fs_ToStr(c_LockTimeout.f_ToIntRoundTowardZero())
				, _Script
			)
		;
		Arguments.f_Insert(_ScriptArguments);

		return Arguments;
	}

	// Pass the CPU and memory defaults explicitly because the profile retains earlier values. Omit a zero disk size so the existing disk
	// keeps its size.
	TCVector<CStr> CColimaSystemActor::fsp_StartArguments(CColimaConfig const &_Config)
	{
		auto &Sizing = _Config.m_Sizing;

		TCVector<CStr> Arguments = fg_CreateVector<CStr>("start", "--vm-type", "vz", "--mount-type", "virtiofs");
		Arguments.f_Insert("--cpu");
		Arguments.f_Insert("{}"_f << (Sizing.m_CPUCount ? Sizing.m_CPUCount : 2));
		Arguments.f_Insert("--memory");
		Arguments.f_Insert(CStr::fs_ToStr(fp64(Sizing.m_MemoryMB ? Sizing.m_MemoryMB : 2048) / 1024.0));

		if (Sizing.m_DiskGB)
		{
			Arguments.f_Insert("--disk");
			Arguments.f_Insert("{}"_f << Sizing.m_DiskGB);
		}

		for (auto &bWritable : _Config.m_Mounts)
		{
			Arguments.f_Insert("--mount");
			Arguments.f_Insert("{}{}"_f << _Config.m_Mounts.fs_GetKey(bWritable) << (bWritable ? ":w" : ""));
		}

		// Pass an explicit empty mount set because otherwise Colima retains profile mounts.
		if (_Config.m_Mounts.f_IsEmpty())
		{
			Arguments.f_Insert("--mount");
			Arguments.f_Insert("none");
		}

		return Arguments;
	}
}
