// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	NContainer::TCVector<NStr::CStr> fg_AppManager_BuildContainerRunArguments(CAppManagerContainerLaunch const &_Launch)
	{
		using namespace NMib::NStr;

		TCVector<CStr> Arguments;

		Arguments.f_Insert("run");
		Arguments.f_Insert("--name");
		Arguments.f_Insert(_Launch.m_ContainerName);
		Arguments.f_Insert("--interactive");

		// Use an init process to reap orphaned application processes.
		Arguments.f_Insert("--init");

		// The agent needs root to install packages and create application accounts regardless of the image's default user.
		Arguments.f_Insert("--user");
		Arguments.f_Insert("0:0");

		// Docker also resolves this name on user-defined networks. The administrator sharing the network chooses the host and environment names.
		if (!_Launch.m_Hostname.f_IsEmpty())
		{
			Arguments.f_Insert("--hostname");
			Arguments.f_Insert(_Launch.m_Hostname);
		}

		if (_Launch.m_bReadOnly)
		{
			Arguments.f_Insert("--read-only");

			// A read-only filesystem still needs a writable /tmp for guest programs. It is memory, which the host can swap like the memory of any
			// process, so the swap setup of the host decides whether it reaches a disk.
			Arguments.f_Insert("--tmpfs");
			Arguments.f_Insert("/tmp");
		}

		if (!_Launch.m_Network.f_IsEmpty())
		{
			Arguments.f_Insert("--network");
			Arguments.f_Insert(_Launch.m_Network);
		}

		if (_Launch.m_MemoryLimitMB != 0)
		{
			Arguments.f_Insert("--memory");
			Arguments.f_Insert("{}m"_f << _Launch.m_MemoryLimitMB);
		}

		if (_Launch.m_CPULimit != 0.0)
		{
			Arguments.f_Insert("--cpus");

			// The Apple runtime requires integral limits without a decimal point. Validation rejects fractions.
			if (_Launch.m_CPULimit.f_Fraction() == 0.0)
				Arguments.f_Insert(CStr::fs_ToStr(_Launch.m_CPULimit.f_ToIntRoundTowardZero()));
			else
				Arguments.f_Insert(CStr::fs_ToStr(_Launch.m_CPULimit));
		}

		for (auto &Mount : _Launch.m_Mounts)
		{
			Arguments.f_Insert("--volume");
			Arguments.f_Insert("{}:{}"_f << _Launch.m_Mounts.fs_GetKey(Mount) << Mount);
		}

		// The Apple runtime accepts read-only binds only as mount options.
		for (auto &Mount : _Launch.m_ReadOnlyMounts)
		{
			if (_Launch.m_bAppleContainer)
			{
				Arguments.f_Insert("--mount");
				Arguments.f_Insert("type=bind,source={},target={},readonly"_f << _Launch.m_ReadOnlyMounts.fs_GetKey(Mount) << Mount);
			}
			else
			{
				Arguments.f_Insert("--volume");
				Arguments.f_Insert("{}:{}:ro"_f << _Launch.m_ReadOnlyMounts.fs_GetKey(Mount) << Mount);
			}
		}

		for (auto &AddHost : _Launch.m_AddHosts)
		{
			Arguments.f_Insert("--add-host");
			Arguments.f_Insert("{}:{}"_f << _Launch.m_AddHosts.fs_GetKey(AddHost) << AddHost);
		}

		for (auto &Variable : _Launch.m_PassEnvironment)
		{
			Arguments.f_Insert("--env");
			Arguments.f_Insert(Variable);
		}

		if (!_Launch.m_WorkingDirectory.f_IsEmpty())
		{
			Arguments.f_Insert("--workdir");
			Arguments.f_Insert(_Launch.m_WorkingDirectory);
		}

		for (auto &Argument : _Launch.m_ExtraArguments)
			Arguments.f_Insert(Argument);

		// Arguments after the image go to its entrypoint. Override the entrypoint to run the agent itself.
		Arguments.f_Insert("--entrypoint");
		Arguments.f_Insert(_Launch.m_Executable);

		Arguments.f_Insert(_Launch.m_Image);

		for (auto &Parameter : _Launch.m_Parameters)
			Arguments.f_Insert(Parameter);

		return Arguments;
	}

	// Docker can report other failures, such as a missing context, as not found.
	bool fg_AppManager_ContainerErrorReportsMissing(NStr::CStr const &_RuntimeExecutable, NStr::CStr const &_ErrorOutput)
	{
		if (_ErrorOutput.f_Find("No such container") >= 0)
			return true;

		return _RuntimeExecutable == "container" && _ErrorOutput.f_Find("not found") >= 0;
	}

	NStr::CStr fg_AppManager_EnvironmentContainerName(NStr::CStr const &_TransformedEnvironmentName)
	{
		using namespace NMib::NStr;

		return "mib-env-{}"_f << _TransformedEnvironmentName;
	}

	// A removal force-removes the container with this name, so no name of an environment container can be it: their prefix is mib-env- and this
	// prefix differs from it before the environment name.
	NStr::CStr fg_AppManager_DataDeleteContainerName(NStr::CStr const &_TransformedEnvironmentName)
	{
		using namespace NMib::NStr;

		return "mib-envdel-{}"_f << _TransformedEnvironmentName;
	}

	// Docker varies the case of its missing-volume error. Apple's volume inspect reports it as not found.
	bool fg_AppManager_ContainerVolumeErrorReportsMissing(NStr::CStr const &_RuntimeExecutable, NStr::CStr const &_ErrorOutput)
	{
		if (_ErrorOutput.f_FindNoCase("No such volume") >= 0)
			return true;

		return _RuntimeExecutable == "container" && _ErrorOutput.f_Find("not found") >= 0;
	}
}

namespace NMib::NCloud::NAppManager
{
	CStr CAppManagerActor::fp_GetContainerRuntimeExecutable(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		return fsp_GetContainerRuntimeExecutable(_pEnvironment->m_Settings);
	}

	CStr CAppManagerActor::fsp_GetContainerRuntimeExecutable(CEnvironmentSettings const &_Settings)
	{
		auto &Runtime = _Settings.m_ContainerRuntime;

		if (Runtime.f_IsEmpty())
		{
#ifdef DPlatformFamily_macOS
			return "container";
#else
			return "docker";
#endif
		}

		if (Runtime == "Docker")
			return "docker";

		if (Runtime == "AppleContainer")
			return "container";

		// Colima runs the Docker daemon, so commands use the Docker CLI.
		if (Runtime == "Colima")
			return "docker";

		return Runtime;
	}

	CStr CAppManagerActor::fp_GetContainerName(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		// Container runtimes are shared across AppManager installations, so use the same installation-specific name transform as for user and
		// group names.
		return fg_AppManager_EnvironmentContainerName(mp_pUniqueUserGroup->f_TransformUserGroup(_pEnvironment->m_Name));
	}

	// The container that deletes the data of a removed environment has a name, so a removal can remove one that an ended command left running
	CStr CAppManagerActor::fp_GetDataDeleteContainerName(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		return fg_AppManager_DataDeleteContainerName(mp_pUniqueUserGroup->f_TransformUserGroup(_pEnvironment->m_Name));
	}

	bool CAppManagerActor::fp_UseOwnAppleContainerSystem()
	{
#ifdef DPlatformFamily_macOS
		return CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot;
#else
		return false;
#endif
	}

	CStr CAppManagerActor::fp_GetAppleContainerAppRoot()
	{
		return mp_State.m_RootDirectory / "AppleContainer";
	}

	void CAppManagerActor::fp_ApplyAppleContainerLaunchEnvironment(CProcessLaunchParams &_LaunchParams)
	{
		// The CLI needs the managed API server's data root. A login session with its own API server can still direct the CLI to that server.
		_LaunchParams.m_Environment["CONTAINER_APP_ROOT"] = fp_GetAppleContainerAppRoot();

		// Daemon PATH can omit the CLI's install location.
		CStr Path = fg_GetSys()->f_GetEnvironmentVariable("PATH");
		if (Path.f_Find("/usr/local/bin") < 0)
			Path = "/usr/local/bin:" + Path;
		if (Path.f_Find("/opt/homebrew/bin") < 0)
			Path = "/opt/homebrew/bin:" + Path;
		_LaunchParams.m_Environment["PATH"] = Path;
	}

	bool CAppManagerActor::fp_UseOwnColimaSystem(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
#ifdef DPlatformFamily_macOS
		return _pEnvironment->m_Settings.m_ContainerRuntime == "Colima";
#else
		return false;
#endif
	}

	bool CAppManagerActor::fsp_SettingsUseOwnColimaSystem(CEnvironmentSettings const &_Settings)
	{
#ifdef DPlatformFamily_macOS
		return _Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && _Settings.m_ContainerRuntime == "Colima";
#else
		return false;
#endif
	}

	// Returns the names of Colima environments that are running or starting, excluding _ExcludeName. When an environment start changes the share
	// set, running environments and starts that have acquired the shared runtime can be restarted.
	TCVector<CStr> CAppManagerActor::fp_RunningColimaEnvironmentNames(CStr const &_ExcludeName)
	{
		TCVector<CStr> Names;
		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Name == _ExcludeName || !fp_UseOwnColimaSystem(pEnvironment))
				continue;

			if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				Names.f_Insert(pEnvironment->m_Name);
		}

		return Names;
	}

	CStr CAppManagerActor::fp_GetColimaAppRoot()
	{
		return mp_State.m_RootDirectory / "Colima";
	}

	CStr CAppManagerActor::fp_GetColimaUser()
	{
#ifdef DPlatformFamily_macOS
		// limactl refuses to run as root. A root AppManager runs Colima under a dedicated account, which performs all host-side operations on
		// virtiofs shares regardless of the user inside the guest.
		if (CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot)
			return mp_pUniqueUserGroup->f_GetUser("MalterlibColima");
#endif
		return {};
	}

	CStr CAppManagerActor::fp_GetColimaGroup()
	{
#ifdef DPlatformFamily_macOS
		if (CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot)
			return mp_pUniqueUserGroup->f_GetGroup("MalterlibColima");
#endif
		return {};
	}

	void CAppManagerActor::fp_ApplyColimaLaunchEnvironment(CProcessLaunchParams &_LaunchParams)
	{
		CStr AppRoot = fp_GetColimaAppRoot();

		// Point the clients at the managed VM's data location and endpoint so the caller's Docker context cannot select another daemon.
		_LaunchParams.m_Environment["COLIMA_HOME"] = AppRoot / "colima";
		_LaunchParams.m_Environment["DOCKER_CONFIG"] = AppRoot / "docker";
		_LaunchParams.m_Environment["DOCKER_HOST"] = "unix://" + (AppRoot / "colima" / "default" / "docker.sock");
		_LaunchParams.m_Environment["HOME"] = AppRoot / "home";

		// Daemon PATH can omit the CLI's install location.
		CStr Path = fg_GetSys()->f_GetEnvironmentVariable("PATH");
		if (Path.f_Find("/usr/local/bin") < 0)
			Path = "/usr/local/bin:" + Path;
		if (Path.f_Find("/opt/homebrew/bin") < 0)
			Path = "/opt/homebrew/bin:" + Path;
		_LaunchParams.m_Environment["PATH"] = Path;
	}

	auto CAppManagerActor::fp_BuildContainerCommandParams(TCSharedPointer<CEnvironment> const &_pEnvironment, TCVector<CStr> &&_Arguments) -> CProcessLaunchParams
	{
		CStr Executable = fp_GetContainerRuntimeExecutable(_pEnvironment);

		bool bOwnAppleContainerSystem = Executable == "container" && fp_UseOwnAppleContainerSystem();

		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable(Executable, fg_Move(_Arguments), mp_State.m_RootDirectory, {});
		LaunchParams.m_bAllowExecutableLocate = true;
		LaunchParams.m_bMergeEnvironment = true;

		if (bOwnAppleContainerSystem)
			fp_ApplyAppleContainerLaunchEnvironment(LaunchParams);
		else if (fp_UseOwnColimaSystem(_pEnvironment))
			fp_ApplyColimaLaunchEnvironment(LaunchParams);

		return LaunchParams;
	}

	TCFuture<void> CAppManagerActor::fp_EnsureAppleContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (fp_GetContainerRuntimeExecutable(_pEnvironment) != "container" || !fp_UseOwnAppleContainerSystem())
			co_return {};

		// Only this AppManager stops the service it started while it runs, so a ready service stays ready.
		if (mp_bAppleContainerSystemReady)
			co_return {};

		if (mp_bAppleContainerSystemStarting)
			co_return co_await mp_OnAppleContainerSystemReady.f_Insert().f_Future();

		mp_bAppleContainerSystemStarting = true;

		bool bReady = false;
		auto Cleanup = g_OnScopeExit / [&, this]
			{
				mp_bAppleContainerSystemStarting = false;
				mp_bAppleContainerSystemReady = bReady;
				auto Waiters = fg_Move(mp_OnAppleContainerSystemReady);
				for (auto &Promise : Waiters)
				{
					if (bReady)
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance("Failed to start the AppManager container system"));
				}
			}
		;

		CStr AppRoot = fp_GetAppleContainerAppRoot();
		CStr KernelMarkerFile = AppRoot / ".MalterlibKernelInstalled";

		struct CPrepareResult
		{
			CStr m_Error;
			CStr m_PlistFile;
			bool m_bKernelInstalled = false;
		};

		CPrepareResult Prepared;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Prepared = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AppRoot, KernelMarkerFile]() -> CPrepareResult
					{
						CPrepareResult Result;

						// Resolve the CLI path before locating the API server because launchd validates its signature by real path.
						CStr Executable;
						for (auto &Candidate : {CStr("/usr/local/bin/container"), CStr("/opt/homebrew/bin/container")})
						{
							if (CFile::fs_FileExists(Candidate))
							{
								Executable = Candidate;
								break;
							}
						}
						if (Executable.f_IsEmpty())
							Executable = NProcess::NPlatform::fg_FindExecutable("container");
						if (Executable.f_IsEmpty())
						{
							Result.m_Error = "The Apple container CLI was not found";
							return Result;
						}

						for (aint Depth = 0; Depth < 16 && CFile::fs_FileExists(Executable, EFileAttrib_Link); ++Depth)
						{
							CStr Target = CFile::fs_ResolveSymbolicLink(Executable);
							if (!Target.f_StartsWith("/"))
								Target = CFile::fs_GetPath(Executable) / Target;
							Executable = Target;
						}

						CStr BinaryDirectory = CFile::fs_GetPath(Executable);
						CStr ApiServer = BinaryDirectory / "container-apiserver";
						if (!CFile::fs_FileExists(ApiServer))
						{
							Result.m_Error = "Found no container-apiserver next to '{}'"_f << Executable;
							return Result;
						}

						CStr InstallRoot = CFile::fs_GetPath(BinaryDirectory);

						auto fEscapeXml = [](CStr const &_Text)
							{
								CStr Escaped = _Text;
								Escaped.f_Replace("&", "&amp;");
								Escaped.f_Replace("<", "&lt;");
								return Escaped;
							}
						;

						// Register the launchd job directly so the calling process's login session cannot select the domain.
						CStr Plist = fg_Format
							(
								"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
								"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
								"<plist version=\"1.0\">\n"
								"<dict>\n"
								"	<key>Label</key>\n"
								"	<string>com.apple.container.apiserver</string>\n"
								"	<key>ProgramArguments</key>\n"
								"	<array>\n"
								"		<string>{}</string>\n"
								"		<string>start</string>\n"
								"	</array>\n"
								"	<key>EnvironmentVariables</key>\n"
								"	<dict>\n"
								"		<key>CONTAINER_APP_ROOT</key>\n"
								"		<string>{}</string>\n"
								"		<key>CONTAINER_INSTALL_ROOT</key>\n"
								"		<string>{}</string>\n"
								"		<key>CONTAINER_LOG_ROOT</key>\n"
								"		<string>{}</string>\n"
								"	</dict>\n"
								"	<key>MachServices</key>\n"
								"	<dict>\n"
								"		<key>com.apple.container.apiserver</key>\n"
								"		<true/>\n"
								"	</dict>\n"
								"	<key>RunAtLoad</key>\n"
								"	<true/>\n"
								"	<key>LimitLoadToSessionType</key>\n"
								"	<array>\n"
								"		<string>Aqua</string>\n"
								"		<string>Background</string>\n"
								"		<string>System</string>\n"
								"	</array>\n"
								"</dict>\n"
								"</plist>\n"
								, fEscapeXml(ApiServer)
								, fEscapeXml(AppRoot)
								, fEscapeXml(InstallRoot)
								, fEscapeXml(AppRoot / "logs")
							)
						;

						CFile::fs_CreateDirectory(AppRoot);
						CFile::fs_CreateDirectory(AppRoot / "apiserver");
						CFile::fs_CreateDirectory(AppRoot / "logs");

						Result.m_PlistFile = AppRoot / "apiserver" / "apiserver.plist";
						CFile::fs_WriteStringToFile(Result.m_PlistFile, Plist);

						Result.m_bKernelInstalled = CFile::fs_FileExists(KernelMarkerFile);

						return Result;
					}
				)
			;
		}

		if (!Prepared.m_Error.f_IsEmpty())
			co_return DMibErrorInstance("Failed to start the AppManager container system: {}"_f << Prepared.m_Error);

		auto fLaunchctl = [this](TCVector<CStr> &&_Arguments)
			{
				CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("/bin/launchctl", fg_Move(_Arguments), mp_State.m_RootDirectory, {});
				LaunchParams.m_bMergeEnvironment = true;

				CProcessLaunchActor::CSimpleLaunch SimpleLaunch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_None);
				SimpleLaunch.m_LogName = "AppleContainer/Launchctl";

				return fp_LaunchShortCommand(SimpleLaunch);
			}
		;

		// The API service can outlive AppManager, and the system domain allows one service with this label per host. Check the service's health
		// even if launchctl bootstrap fails because it may already be loaded. A loaded service is this AppManager's: one AppManager per host runs
		// its own Apple container system.
		// Shutdown, and a destroy without a shutdown, end the start instead of reloading the service, which the stops of the containers at
		// shutdown and the force-stops of a destroy use.
		auto fShutdownStarted = [this]
			{
				return mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown;
			}
		;

		if (fShutdownStarted())
			co_return DMibErrorInstance("The AppManager is shutting down");

		auto BootstrapResult = co_await fLaunchctl(fg_CreateVector<CStr>("bootstrap", "system", Prepared.m_PlistFile)).f_Wrap();

		CStr LastError;
		bool bHealthy = false;
		for (aint Attempt = 0; !bHealthy && Attempt < 6; ++Attempt)
		{
			if (Attempt != 0 && Attempt != 3)
				co_await fg_Timeout(2.0);

			if (fShutdownStarted())
				co_return DMibErrorInstance("The AppManager is shutting down");

			if (Attempt == 3)
			{
				// A loaded service can retain stale configuration.
				auto BootOutResult = co_await fLaunchctl(fg_CreateVector<CStr>("bootout", "system/com.apple.container.apiserver")).f_Wrap();
				if (fShutdownStarted())
					co_return DMibErrorInstance("The AppManager is shutting down");

				BootstrapResult = co_await fLaunchctl(fg_CreateVector<CStr>("bootstrap", "system", Prepared.m_PlistFile)).f_Wrap();
			}

			CProcessLaunchActor::CSimpleLaunch SimpleLaunch
				(
					fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("list"))
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				)
			;
			SimpleLaunch.m_LogName = "AppleContainer/HealthCheck";

			// A service that accepts the connection without answering would hold every start that waits for the system, so a check that doesn't
			// end within mc_ShortCommandTimeout ends with its process tree and the next attempt runs.
			auto Health = co_await fp_LaunchShortCommand(fg_Move(SimpleLaunch)).f_Wrap();

			if (Health)
				bHealthy = true;
			else
				LastError = Health.f_GetExceptionStr();
		}

		if (!bHealthy)
		{
			CStr LogFile = AppRoot / "logs" / "container-apiserver.log";

			CStr LogTail;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				LogTail = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [LogFile]() -> CStr
						{
							try
							{
								if (!CFile::fs_FileExists(LogFile))
									return {};

								constexpr umint c_MaxTailLen = 4096;

								CStr Contents = CFile::fs_ReadStringFromFile(LogFile);
								if (Contents.f_GetLen() <= c_MaxTailLen)
									return Contents;

								CStr Tail = Contents.f_Extract(Contents.f_GetLen() - c_MaxTailLen);

								// The byte limit can start output halfway through a log line.
								aint iNewline = Tail.f_Find("\n");
								if (iNewline >= 0)
									Tail = Tail.f_Extract(iNewline + 1);

								return Tail;
							}
							catch (CException const &)
							{
								return {};
							}
						}
					)
				;
			}

			if (LogTail.f_IsEmpty())
				co_return DMibErrorInstance("Failed to start the AppManager container system: {}"_f << LastError);

			co_return DMibErrorInstance
				(
					"Failed to start the AppManager container system: {}\n"
					"API server log tail:\n"
					"{}"_f
					<< LastError
					<< LogTail
				)
			;
		}

		// Apple containers need a default kernel before booting. Install the recommended one once per app root. The runtime fetches its init
		// image on demand.
		if (!Prepared.m_bKernelInstalled)
		{
			CProcessLaunchActor::CSimpleLaunch SimpleLaunch
				(
					fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("system", "kernel", "set", "--recommended", "--force"))
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				)
			;
			SimpleLaunch.m_LogName = "AppleContainer/KernelInstall";

			// The kernel is downloaded, which can take long, and shutdown ends the start that waits for it
			auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch)).f_Wrap();

			if (!Result)
				co_return DMibErrorInstance("Failed to install the default container kernel: {}"_f << Result.f_GetExceptionStr());

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [KernelMarkerFile]()
						{
							CFile::fs_WriteStringToFile(KernelMarkerFile, "installed");
						}
					)
				;
			}
		}

		bReady = true;

		co_return {};
	}

	COnScopeExitShared CAppManagerActor::fp_UseColimaSystem()
	{
		++mp_nColimaSystemUses;

		return g_OnScopeExitShared / [this]
			{
				if (--mp_nColimaSystemUses)
					return;

				auto Waiters = fg_Move(mp_OnColimaSystemUnused);
				for (auto &Promise : Waiters)
					Promise.f_SetResult();
			}
		;
	}

	// Returns a use of the Colima VM, which the caller keeps while it runs commands in the VM, like the container commands of a start, pull or
	// removal. A start or restart of the VM waits until no use is kept, and new uses wait while it runs, so the VM doesn't stop below those
	// commands. A caller that keeps a use must not wait for a start of an environment, since that start can wait for a restart that waits for the
	// use. Stops take no use: a restart stops the running environments itself and waits for stops in progress, stops that begin while it stops or
	// boots the VM don't wait for it, and a stop counts a stopped VM as a stopped container.
	TCFuture<COnScopeExitShared> CAppManagerActor::fp_EnsureColimaSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch)
	{
		if (!fp_UseOwnColimaSystem(_pEnvironment))
			co_return {};

		// Shutdown ends the waits of the starts and restarts of the VM, and the start of the VM that runs issues no further colima commands.
		if (mp_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		// A pull applies the changed settings of the VM with its use, which would restart the VM while a --colima-settings batch still stops the
		// environments in it, also when the batch began while the pull waited for the VM. Starts aren't refused or deferred, as the start of a
		// guest-requested restart or an --environment-start: such a start restarts the VM early, and the batch then stops and starts the environments
		// that the restart started again, which ends with them running with the new settings. Deferring them would need the batch to reserve its
		// environments, also against its own starts.
		auto fSettingsBatchRefuses = [&]
			{
				return _bRefuseDuringSettingsBatch && mp_nColimaSettingsBatches;
			}
		;
		if (fSettingsBatchRefuses())
			co_return DMibErrorInstance("The colima settings are being applied");

		// New uses wait for a start or restart that runs.
		if (mp_bColimaSystemRestarting)
		{
			co_await mp_OnColimaSystemReady.f_Insert().f_Future();
			co_return co_await fp_EnsureColimaSystem(_pEnvironment, _bRefuseDuringSettingsBatch);
		}

		// A container that escapes to the Colima VM can reach every share. Share only read-only agent directories, backing-image directories and
		// approved extra mounts. The share set is fixed at startup, so a change requires a VM restart. Storage must be ready before its
		// environment can start. Share newly available storage on the next start.
		TCMap<CStr, bool> Mounts; // Maps host paths to whether the shares are writable.
		TCVector<CColimaEnvironmentDirectories> EnvironmentDirectories;
		CStr ConfigFingerprint;
		// The sizing is taken with the shares, so the start arguments match the recorded configuration when the settings change during the start.
		uint32 nCPUs = 0;
		uint64 MemoryMB = 0;
		uint64 DiskGB = 0;
		auto fCollectShares = [&]
			{
				Mounts.f_Clear();
				EnvironmentDirectories.f_Clear();
				ConfigFingerprint.f_Clear();
				nCPUs = mp_ColimaCPUCount;
				MemoryMB = mp_ColimaMemoryMB;
				DiskGB = mp_ColimaDiskGB;

				for (auto &pOtherEnvironment : mp_Environments)
				{
					auto &Environment = *pOtherEnvironment;
					if (Environment.m_bDeleted || Environment.m_bRemoving)
						continue;

					if (Environment.m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container)
						continue;

					if (!fp_UseOwnColimaSystem(pOtherEnvironment))
						continue;

					CStr StorageError;
					CAppManagerInterface::EStatusSeverity StorageSeverity;
					if (!fp_EnvironmentStorageReady(Environment, StorageError, StorageSeverity))
						continue;

					auto &Directories = EnvironmentDirectories.f_Insert();
					Directories.m_StorageDirectory = fp_GetEnvironmentStorageDirectory(Environment);
					Directories.m_AgentDirectory = fp_GetEnvironmentAgentDirectory(Environment);
					Directories.m_DataDirectory = fp_GetEnvironmentDataDirectory(Environment);

					if (!Mounts.f_FindEqual(Directories.m_AgentDirectory))
						Mounts[Directories.m_AgentDirectory] = false;
					Mounts[Directories.m_DataDirectory] = true;

					for (auto &Mount : Environment.m_Settings.m_ContainerExtraMounts)
						Mounts[Environment.m_Settings.m_ContainerExtraMounts.fs_GetKey(Mount)] = true;
				}

				for (auto &bWritable : Mounts)
					ConfigFingerprint += "{}{}\n"_f << Mounts.fs_GetKey(bWritable) << (bWritable ? ":w" : "");
				ConfigFingerprint += "CPUCount={}\n"_f << nCPUs;
				ConfigFingerprint += "MemoryMB={}\n"_f << MemoryMB;
				ConfigFingerprint += "DiskGB={}\n"_f << DiskGB;
			}
		;

		fCollectShares();

		// Removal only needs a running VM, so defer dropping its shares until the next start. Only this AppManager stops its Colima VM while it
		// runs, and a VM that exits below running environments clears the ready state when their agents disconnect.
		auto fSharesApplied = [&]
			{
				return mp_bColimaSystemReady && (_pEnvironment->m_bRemoving || mp_ColimaConfigFingerprint == ConfigFingerprint);
			}
		;

		if (fSharesApplied())
			co_return fp_UseColimaSystem();

		// A start or restart that waits for the uses to end may apply different settings.
		if (mp_bColimaSystemStarting)
		{
			co_await mp_OnColimaSystemReady.f_Insert().f_Future();
			co_return co_await fp_EnsureColimaSystem(_pEnvironment, _bRefuseDuringSettingsBatch);
		}

		mp_bColimaSystemStarting = true;

		bool bReady = false;
		bool bRefusedUnchanged = false; // The VM is as it was, so the waiters try again.
		auto Cleanup = g_OnScopeExit / [&, this]
			{
				mp_bColimaSystemStarting = false;
				mp_bColimaSystemRestarting = false;
				if (!bRefusedUnchanged)
				{
					mp_bColimaSystemStopped = false;
					mp_bColimaSystemReady = bReady;
				}
				auto Waiters = fg_Move(mp_OnColimaSystemReady);
				for (auto &Promise : Waiters)
				{
					if (bReady || bRefusedUnchanged)
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance("Failed to start the AppManager colima system"));
				}
			}
		;

		// Uses can still be taken while this waits, since an operation that keeps one can wait for a start that takes another.
		while (mp_nColimaSystemUses)
		{
			if (mp_bStoppingApp)
				co_return DMibErrorInstance("The AppManager is shutting down");

			co_await mp_OnColimaSystemUnused.f_Insert().f_Future();
		}

		if (mp_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		if (fSettingsBatchRefuses())
		{
			bRefusedUnchanged = true;
			co_return DMibErrorInstance("The colima settings are being applied");
		}

		// The uses of the wait can add, change or remove environments, and a removal deletes the storage the list shares.
		fCollectShares();

		if (fSharesApplied())
		{
			bReady = true;
			co_return fp_UseColimaSystem();
		}

		mp_bColimaSystemRestarting = true;

		// A removal can invalidate the share list while startup is suspended. Do not record that stale list.
		umint SharesGeneration = mp_ColimaSharesGeneration;

		CStr AppRoot = fp_GetColimaAppRoot();
		CStr User = fp_GetColimaUser();
		CStr Group = fp_GetColimaGroup();
		CStr MarkerFile = AppRoot / ".MalterlibColimaConfig";

		struct CPrepareResult
		{
			CStr m_Error;
			CStr m_Info;
			CStr m_Executable;
			CStr m_PreviousConfig;
		};

		CPrepareResult Prepared;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Prepared = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AppRoot, User, Group, MarkerFile, EnvironmentDirectories]() -> CPrepareResult
					{
						CPrepareResult Result;

						for (auto &Candidate : {CStr("/usr/local/bin/colima"), CStr("/opt/homebrew/bin/colima")})
						{
							if (CFile::fs_FileExists(Candidate))
							{
								Result.m_Executable = Candidate;
								break;
							}
						}
						if (Result.m_Executable.f_IsEmpty())
							Result.m_Executable = NProcess::NPlatform::fg_FindExecutable("colima");
						if (Result.m_Executable.f_IsEmpty())
						{
							Result.m_Error = "The colima CLI was not found";
							return Result;
						}

						CFile::fs_CreateDirectory(AppRoot);
						CFile::fs_CreateDirectory(AppRoot / "colima");
						CFile::fs_CreateDirectory(AppRoot / "docker");
						CFile::fs_CreateDirectory(AppRoot / "home");

						if (CFile::fs_FileExists(MarkerFile))
							Result.m_PreviousConfig = CFile::fs_ReadStringFromFile(MarkerFile);

						if (!User.f_IsEmpty())
						{
							CStr GroupID;
							if (!NSys::fg_UserManagement_GroupExists(Group, GroupID))
							{
								NSys::fg_UserManagement_CreateGroup(Group, GroupID);
								Result.m_Info += fg_Format("Created group '{}' with resulting group ID: {}\n", Group, GroupID);
							}

							CStr UserID;
							if (!NSys::fg_UserManagement_UserExists(User, UserID))
							{
								NSys::fg_UserManagement_CreateUser(Group, User, "", User, AppRoot / "home", UserID, NSys::EUserManagementCreateUserFlag_None);
								Result.m_Info += fg_Format("Created user '{}' with resulting user ID: {}\n", User, UserID);
							}

							if (CFile::fs_GetOwner(AppRoot) != User)
								CFile::fs_SetOwnerAndGroupRecursive(AppRoot, User, Group);
						}

						// Colima can only share existing directories.
						for (auto &Directories : EnvironmentDirectories)
							fsp_PrepareColimaEnvironmentDirectories(Directories, User, Group);

						return Result;
					}
				)
			;
		}

		if (!Prepared.m_Error.f_IsEmpty())
			co_return DMibErrorInstance("Failed to start the AppManager colima system: {}"_f << Prepared.m_Error);

		if (!Prepared.m_Info.f_IsEmpty())
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", CStr(Prepared.m_Info.f_Trim()));

		// Shutdown ends the colima commands of a start, which a stop of the environment that started it waits for, and refuses later ones.
		auto fColima = [this, &Prepared, &User, &Group](TCVector<CStr> &&_Arguments, auto _Flags) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
			{
				CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable(Prepared.m_Executable, fg_Move(_Arguments), fp_GetColimaAppRoot(), {});
				LaunchParams.m_bMergeEnvironment = true;
				LaunchParams.m_RunAsUser = User;
				LaunchParams.m_RunAsGroup = Group;
				fp_ApplyColimaLaunchEnvironment(LaunchParams);

				CProcessLaunchActor::CSimpleLaunch SimpleLaunch(LaunchParams, _Flags);
				SimpleLaunch.m_LogName = "Colima/System";

				return fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch));
			}
		;

		// Attempt to restart the collected environments even if restarting the shared VM fails.
		TCVector<TCSharedPointer<CEnvironment>> RestartEnvironments;
		auto RestartCollected = g_OnScopeExit / [this, &RestartEnvironments]
			{
				for (auto &pEnvironment : RestartEnvironments)
				{
					// A removal, a container replacement after a pull or a settings batch that stopped the environment decides itself whether it
					// runs again.
					if
					(
						pEnvironment->m_bDeleted
						|| pEnvironment->m_bStoppedManually
						|| pEnvironment->m_bRemoving
						|| pEnvironment->m_bReplacingContainerAfterPull
						|| pEnvironment->m_bSettingsRestartPending
					)
					{
						continue;
					}

					fp_EnsureEnvironmentStarted(pEnvironment) > [this, Name = pEnvironment->m_Name](TCAsyncResult<void> &&_Result)
						{
							if (!_Result)
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to start environment '{}' after the colima restart: {}", Name, _Result.f_GetExceptionStr());

							fp_UpdateApplicationDependencies();
						}
					;
				}
			}
		;

		bool bRunning = false;
		{
			auto Status = co_await fColima(fg_CreateVector<CStr>("status"), CProcessLaunchActor::ESimpleLaunchFlag_None).f_Wrap();
			bRunning = Status && Status->m_ExitCode == 0;
		}

		// Keep the current shares during removal to avoid restarting every other Colima environment. A later start or pull of any Colima
		// environment applies the shares that a removal left, so it can restart environments its caller has no access to; the caller only chooses
		// when that restart happens.
		if (bRunning && _pEnvironment->m_bRemoving)
			ConfigFingerprint = Prepared.m_PreviousConfig;

		if (!bRunning || Prepared.m_PreviousConfig != ConfigFingerprint)
		{
			// Share and sizing changes require a VM restart.
			if (bRunning)
			{
				// All running Colima environments share the VM, including _pEnvironment while an image pull ensures the system. Starts keep a
				// use until they end, so the environments that are starting now wait for this restart and stay out of it, also when the agent
				// of a container that outlived an AppManager restart has connected: a stop would wait for that start. The VM stop ends such a
				// container, and its start starts it again after this restart. The idle waits end when the environment stops, since a start
				// after that waits for this restart too. A stop of a starting environment waits for its start, so for this restart and the
				// uses it waits for, like an image pull. colima stop shuts the VM down, which closes the connection of the ended container's
				// agent long before the VM is back, so the waiting start sees that agent gone and waits for the agent of the container it starts.
				for (auto &pEnvironment : mp_Environments)
				{
					if (fp_UseOwnColimaSystem(pEnvironment) && pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
						RestartEnvironments.f_Insert(fg_TempCopy(pEnvironment));
				}

				// The idle waits of all the environments share one guest deadline, so guest work can't hold up the restart longer than the limit.
				// The file applies of all of them stay closed from that deadline until the stops below have begun, so an install that finished
				// staging can't start replacing files between the waits, between the last wait and the stop, or in an environment that the loop
				// reaches after the deadline.
				fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
				TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
				pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
				for (auto &pEnvironment : RestartEnvironments)
					pFileApplyClosure->f_AddEnvironment(pEnvironment);

				for (auto &pEnvironment : RestartEnvironments)
				{
					co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, true, pFileApplyClosure);

					// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine
					// through the actor queue, where an update can be admitted first, so wait again with admission closed.
					++pEnvironment->m_nUpdateAdmissionClosed;
					auto ReopenUpdateAdmission = g_OnScopeExit / [pEnvironment]
						{
							--pEnvironment->m_nUpdateAdmissionClosed;
						}
					;

					co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, true, pFileApplyClosure);

					// A stop would wait for the start of an environment that stopped during the idle waits, which waits for this restart.
					if (!pEnvironment->f_IsStarted())
						continue;

					co_await fp_StopEnvironmentInternal(pEnvironment);
				}
			}

			// Stops take no use, and a stop that began before the flag below runs container commands without it. While the VM stops or boots
			// those fail, and the status fallback can find the VM running again. Such a stop has passed its wait for a start, so it doesn't wait
			// for this start or restart.
			while (true)
			{
				TCSharedPointer<CEnvironment> pStoppingEnvironment;
				for (auto &pEnvironment : mp_Environments)
				{
					if (pEnvironment->m_bStopping && fp_UseOwnColimaSystem(pEnvironment))
					{
						pStoppingEnvironment = pEnvironment;
						break;
					}
				}

				if (!pStoppingEnvironment)
					break;

				auto StopResult = co_await pStoppingEnvironment->m_OnStopFinished.f_Insert().f_Future().f_Wrap();
				if (!StopResult)
				{
					DMibLogWithCategory
						(
							Malterlib/Cloud/AppManager
							, Warning
							, "Stop of environment '{}' before the colima start failed: {}"
							, pStoppingEnvironment->m_Name
							, StopResult.f_GetExceptionStr()
						)
					;
				}
			}

			// No environment runs in the VM from here on, and new starts wait for this restart. Stops that begin while the VM stops run their
			// container commands, which the runtime can fail to answer until the VM is down, and fall back to the force-stop like any failed stop.
			if (bRunning)
			{
				// A running VM would accept the start without applying the new shares.
				auto StopResult = co_await fColima(fg_CreateVector<CStr>("stop"), CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode).f_Wrap();
				if (!StopResult)
				{
					auto Status = co_await fColima(fg_CreateVector<CStr>("status"), CProcessLaunchActor::ESimpleLaunchFlag_None).f_Wrap();
					if (!Status || Status->m_ExitCode == 0)
						co_return DMibErrorInstance("Failed to stop the AppManager colima system to change its configuration: {}"_f << StopResult.f_GetExceptionStr());

					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "colima stop failed, but the machine stopped: {}", StopResult.f_GetExceptionStr());
				}
			}

			// The VM is down until the start below boots it, with every container in it stopped, also one whose agent hasn't connected yet, so
			// stops that begin now count their containers as stopped instead of waiting for a runtime that doesn't answer while the VM boots.
			mp_bColimaSystemStopped = true;

			// Colima saves the previous sizing in its profile. Pass its defaults of two CPUs and 2 GiB of memory explicitly. The disk cannot
			// shrink, so the default disk size applies only to a new VM.
			TCVector<CStr> StartArguments = fg_CreateVector<CStr>("start", "--vm-type", "vz", "--mount-type", "virtiofs");
			StartArguments.f_Insert("--cpu");
			StartArguments.f_Insert("{}"_f << (nCPUs ? nCPUs : 2));
			StartArguments.f_Insert("--memory");
			StartArguments.f_Insert(CStr::fs_ToStr(fp64(MemoryMB ? MemoryMB : 2048) / 1024.0));
			if (DiskGB)
			{
				StartArguments.f_Insert("--disk");
				StartArguments.f_Insert("{}"_f << DiskGB);
			}
			for (auto &bWritable : Mounts)
			{
				StartArguments.f_Insert("--mount");
				StartArguments.f_Insert("{}{}"_f << Mounts.fs_GetKey(bWritable) << (bWritable ? ":w" : ""));
			}

			auto StartResult = co_await fColima(fg_Move(StartArguments), CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode).f_Wrap();
			if (!StartResult)
				co_return DMibErrorInstance("Failed to start the AppManager colima system: {}"_f << StartResult.f_GetExceptionStr());

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						(
							g_Dispatch(BlockingActorCheckout) / [MarkerFile, ConfigFingerprint]()
							{
								CFile::fs_WriteStringToFile(MarkerFile, ConfigFingerprint);
							}
						)
						% "Failed to save the colima configuration state"
					)
				;
			}

			// A removal can delete this marker before the write recreates it.
			if (SharesGeneration != mp_ColimaSharesGeneration)
				co_await fp_ForgetColimaShares().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to reset the colima configuration state");
		}

		CStr LastError;
		bool bHealthy = false;
		for (aint Attempt = 0; !bHealthy && Attempt < 6; ++Attempt)
		{
			if (Attempt != 0)
				co_await fg_Timeout(2.0);

			if (mp_bStoppingApp)
				co_return DMibErrorInstance("The AppManager is shutting down");

			// The check asks the Docker daemon of the managed VM directly, since the runtime of _pEnvironment can change while this suspends, as for
			// a pull of a stopped environment without a container, and the starts that wait for this VM only need it
			CProcessLaunchParams HealthParams = CProcessLaunchParams::fs_LaunchExecutable("docker", fg_CreateVector<CStr>("ps"), mp_State.m_RootDirectory, {});
			HealthParams.m_bAllowExecutableLocate = true;
			HealthParams.m_bMergeEnvironment = true;
			fp_ApplyColimaLaunchEnvironment(HealthParams);

			CProcessLaunchActor::CSimpleLaunch SimpleLaunch(fg_Move(HealthParams), CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode);
			SimpleLaunch.m_LogName = "Colima/HealthCheck";

			// A daemon that accepts the connection without answering would hold every start that waits for the VM, so a check that doesn't end
			// within mc_ShortCommandTimeout ends with its process tree and the next attempt runs.
			auto Health = co_await fp_LaunchShortCommand(fg_Move(SimpleLaunch)).f_Wrap();

			if (Health)
				bHealthy = true;
			else
				LastError = Health.f_GetExceptionStr();
		}

		if (!bHealthy)
			co_return DMibErrorInstance("The docker daemon in the colima virtual machine is not responding: {}"_f << LastError);

		if (SharesGeneration == mp_ColimaSharesGeneration)
			mp_ColimaConfigFingerprint = ConfigFingerprint;

		bReady = true;

		co_return fp_UseColimaSystem();
	}

	// Colima retains a share even if its directory is deleted. Forget the recorded configuration so the next start restarts the VM before
	// reusing that host path.
	TCFuture<void> CAppManagerActor::fp_ForgetColimaShares()
	{
		++mp_ColimaSharesGeneration;
		mp_ColimaConfigFingerprint.f_Clear();

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [MarkerFile = fp_GetColimaAppRoot() / ".MalterlibColimaConfig"]()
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

	// Blocks on filesystem access. The Colima user needs to traverse to the read-only agent share and own the data directory where the VM
	// creates its image. Change only directory ownership because the VM can place links below it.
	void CAppManagerActor::fsp_PrepareColimaEnvironmentDirectories(CColimaEnvironmentDirectories const &_Directories, CStr const &_User, CStr const &_Group)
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

		// Restrict the data directory to its owner to protect the backing image from other host users. Colima still needs to traverse the
		// storage directory above it.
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

	TCFuture<void> CAppManagerActor::fp_PrepareColimaDataDirectory(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		CColimaEnvironmentDirectories Directories;
		Directories.m_StorageDirectory = fp_GetEnvironmentStorageDirectory(*_pEnvironment);
		Directories.m_AgentDirectory = fp_GetEnvironmentAgentDirectory(*_pEnvironment);
		Directories.m_DataDirectory = fp_GetEnvironmentDataDirectory(*_pEnvironment);

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [Directories, User = fp_GetColimaUser(), Group = fp_GetColimaGroup()]()
					{
						fsp_PrepareColimaEnvironmentDirectories(Directories, User, Group);
					}
				)
				% "Failed to prepare the data directory for the colima user"
			)
		;

		co_return {};
	}

	// Returns the use of fp_EnsureColimaSystem for a Colima environment, otherwise an empty use.
	TCFuture<COnScopeExitShared> CAppManagerActor::fp_EnsureContainerSystem(TCSharedPointer<CEnvironment> _pEnvironment, bool _bRefuseDuringSettingsBatch)
	{
		if (fp_UseOwnColimaSystem(_pEnvironment))
			co_return co_await fp_EnsureColimaSystem(_pEnvironment, _bRefuseDuringSettingsBatch);

		co_await fp_EnsureAppleContainerSystem(_pEnvironment);

		co_return {};
	}

	// The container gets the host-written agent directory read-only, its data storage read-write and nothing else of the host but the agent socket
	// and the extra mounts the host allowed. Sets o_Error when the launch can't be built
	auto CAppManagerActor::fp_BuildEnvironmentContainerLaunch(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_AgentExecutableName, CStr &o_Error)
		-> CAppManagerContainerLaunch
	{
		auto &Settings = _pEnvironment->m_Settings;

		bool bAppleContainer = fp_GetContainerRuntimeExecutable(_pEnvironment) == "container";

		CStr AgentRoot = mcp_pEnvironmentAgentRootContainer;
		CStr StateRoot = CStr(mcp_pEnvironmentDataRootContainer) / "Agent";

		CAppManagerContainerLaunch Launch;
		Launch.m_ContainerName = fp_GetContainerName(_pEnvironment);

		// Set the name at creation because Docker's default capabilities prevent guest renaming. The name distinguishes hosts, while multiple
		// AppManagers on a host may share it.
		Launch.m_Hostname = fp_GetEnvironmentHostName(*_pEnvironment, o_Error);
		if (!o_Error.f_IsEmpty())
			return {};

		Launch.m_Image = Settings.m_ContainerImage;
		Launch.m_MemoryLimitMB = Settings.m_MemoryLimitMB;
		Launch.m_CPULimit = Settings.m_CPULimit;
		Launch.m_bReadOnly = Settings.m_bContainerReadOnly;
		Launch.m_ExtraArguments = Settings.m_ContainerExtraArguments;
		Launch.m_WorkingDirectory = AgentRoot;

		// On restart, the container resolves Current again.
		Launch.m_Executable = AgentRoot / "Current" / _AgentExecutableName;
		Launch.m_Parameters = {"--daemon-run-standalone", "--log-to-stderr"};

		// An empty setting selects the runtime's default network, which other environments share. The agent reaches AppManager through the agent
		// socket or the environment listen, depending on the runtime.
		Launch.m_Network = Settings.m_ContainerNetwork;

		Launch.m_ReadOnlyMounts[fp_GetEnvironmentAgentDirectory(*_pEnvironment)] = AgentRoot;
		Launch.m_bAppleContainer = bAppleContainer;

		// Preserve application storage across container recreation. Colima shares the host directory containing the backing image over virtiofs
		// and loop-mounts the image inside the VM.
		if (fp_EnvironmentUsesHostDataDirectory(*_pEnvironment))
			Launch.m_Mounts[fp_GetEnvironmentDataDirectory(*_pEnvironment) / "Root"] = mcp_pEnvironmentDataRootContainer;
		else if (fp_UseOwnColimaSystem(_pEnvironment))
			Launch.m_Mounts[fp_GetEnvironmentDataVolumeMountPath(*_pEnvironment)] = mcp_pEnvironmentDataRootContainer;
		else
			Launch.m_Mounts[fp_GetEnvironmentDataVolumeName(*_pEnvironment)] = mcp_pEnvironmentDataRootContainer;

		// Mount the directory so the agent sees a replacement socket after AppManager restarts. Connecting needs no write access to the
		// directory.
		if (fp_EnvironmentUsesAgentSocket(_pEnvironment))
		{
			CStr SocketDirectory = fp_GetEnvironmentAgentSocketDirectory(*_pEnvironment).m_SocketDirectory;
			Launch.m_ReadOnlyMounts[SocketDirectory] = SocketDirectory;
		}

		// The Colima VM shares the extra mounts that the settings had when it started. An administrator doesn't change the extra mounts of an
		// environment while it starts, and a change takes effect at --environment-restart, whose start restarts the VM for new shares.
		for (auto &Mount : Settings.m_ContainerExtraMounts)
			Launch.m_Mounts[Settings.m_ContainerExtraMounts.fs_GetKey(Mount)] = Mount;

		// The Apple runtime has no --add-host option.
		if (Launch.m_Network != "host" && !bAppleContainer)
		{
			CStr Host = mp_State.m_LocalAddress.f_GetHost();
			if (!Host.f_IsEmpty() && !Host.f_StartsWith("UNIX("))
				Launch.m_AddHosts[Host] = "host-gateway";
		}

		// Other container processes can inherit the environment. Pass only launch and connection parameters there, and keep the agent identity
		// in its deployment settings.
		Launch.m_PassEnvironment =
			{
				"MalterlibDistributedAppInterfaceServerAddress"
				, "MalterlibDistributedAppInterfaceServerRequestTicket"
				, "MalterlibDistributedAppInterfaceServerLaunchID"
				, "MalterlibDistributedAppInterfaceServerOptions"
				, "MalterlibProtectedEnvironment"
				, "HOME={}/.home"_f << StateRoot
				, "TMPDIR={}/.tmp"_f << StateRoot
			}
		;

		return Launch;
	}

	// Linux can keep container data in the host filesystem under an encrypted parent. macOS runtimes need the filesystem inside their VM.
	bool CAppManagerActor::fp_EnvironmentUsesHostDataDirectory(CEnvironment const &_Environment)
	{
#ifdef DPlatformFamily_macOS
		return false;
#else
		return _Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container;
#endif
	}

	CStr CAppManagerActor::fp_GetEnvironmentDataVolumeName(CEnvironment const &_Environment)
	{
		return "mib-env-{}-data"_f << mp_pUniqueUserGroup->f_TransformUserGroup(_Environment.m_Name);
	}

	CStr CAppManagerActor::fp_GetEnvironmentDataVolumeImagePath(CEnvironment const &_Environment)
	{
		// Keep the backing image in the host environment storage so it survives a Colima VM rebuild.
		return fp_GetEnvironmentDataDirectory(_Environment) / "DataDisk.img";
	}

	CStr CAppManagerActor::fp_GetEnvironmentDataVolumeMountPath(CEnvironment const &_Environment)
	{
		return "/mnt/malterlib/{}"_f << fp_GetEnvironmentDataVolumeName(_Environment);
	}

	// Shutdown ends the scripts, like the preparation of a data volume, which can install packages in the VM, during a start that a stop of the
	// environment waits for, and refuses later ones. Ending the colima command doesn't end the script in the VM, so the scripts with the same
	// _LockName run one at a time in the VM, and a script ends the one that an ended command left running before it starts. The script runs in
	// a process group of its own, which the next one kills and waits for, so that a command the kill interrupts in the kernel, like a mount, has
	// ended before the next script looks at what it changes. The group stays recorded until a script saw it exit or the script ended by itself,
	// since the kill releases the lock at once. A script fails when the recorded group is still there after mc_ShortCommandTimeout, as when the
	// command is stuck in the kernel. A script that doesn't get the lock reads the recorded holder again at every attempt, since a holder records
	// itself only after it got the lock, and fails when it doesn't get the lock within mc_ShortCommandTimeout. The commands of the script don't
	// hold the lock, so a service that one of them starts doesn't keep later scripts waiting.
	auto CAppManagerActor::fp_RunColimaVMScript(CStr _Script, CStr _LockName, CStr _LogName) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		// The script runs under dash, the sh of the Ubuntu guest of Colima, whose kill doesn't accept -- before a process group.
		CStr Script = fg_Format
			(
				"set -e\n"
				"Lock={}\n"
				"exec 9>\"$Lock\"\n"
				"LockWaited=0\n"
				"while ! flock -n 9; do\n"
				"	Previous=\"$(cat \"$Lock.pid\" 2>/dev/null || true)\"\n"
				"	if [ -n \"$Previous\" ] && [ \"$(readlink \"/proc/$Previous/fd/9\" 2>/dev/null || true)\" = \"$Lock\" ]; then\n"
				"		kill -KILL \"-$Previous\" 2>/dev/null || true\n"
				"	fi\n"
				"	LockWaited=$((LockWaited + 1))\n"
				"	if [ $LockWaited -gt {} ]; then\n"
				"		echo \"Another script held $Lock for {} seconds\" >&2\n"
				"		exit 1\n"
				"	fi\n"
				"	sleep 0.1\n"
				"done\n"
				"Previous=\"$(cat \"$Lock.pid\" 2>/dev/null || true)\"\n"
				"if [ -n \"$Previous\" ]; then\n"
				"	Waited=0\n"
				"	while kill -0 \"-$Previous\" 2>/dev/null; do\n"
				"		Waited=$((Waited + 1))\n"
				"		if [ $Waited -gt {} ]; then\n"
				"			echo \"The process group $Previous of a killed script that held $Lock did not exit within {} seconds\" >&2\n"
				"			exit 1\n"
				"		fi\n"
				"		sleep 0.1\n"
				"	done\n"
				"fi\n"
				"echo $$ > \"$Lock.pid\"\n"
				"set +e\n"
				"(\n"
				"set -e\n"
				"{}"
				") 9>&-\n"
				"Status=$?\n"
				": > \"$Lock.pid\"\n"
				"exit $Status\n"
				, NStr::fg_StrEscapeBashSingleQuotes(CStr("/run/malterlib-{}.lock"_f << _LockName))
				, (mc_ShortCommandTimeout * 10.0).f_ToIntRoundTowardZero()
				, mc_ShortCommandTimeout.f_ToIntRoundTowardZero()
				, (mc_ShortCommandTimeout * 10.0).f_ToIntRoundTowardZero()
				, mc_ShortCommandTimeout.f_ToIntRoundTowardZero()
				, _Script
			)
		;

		co_return co_await fp_RunColima(fg_CreateVector<CStr>("ssh", "--", "sudo", "setsid", "-w", "/bin/sh", "-c", fg_Move(Script)), fg_Move(_LogName), true);
	}

	auto CAppManagerActor::fp_RunColima(TCVector<CStr> _Arguments, CStr _LogName, bool _bEndedAtShutdown) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		CStr User = fp_GetColimaUser();
		CStr Group = fp_GetColimaGroup();

		CStr Executable;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Executable = co_await
				(
					g_Dispatch(BlockingActorCheckout) / []() -> CStr
					{
						for (auto &Candidate : {CStr("/usr/local/bin/colima"), CStr("/opt/homebrew/bin/colima")})
						{
							if (CFile::fs_FileExists(Candidate))
								return fg_TempCopy(Candidate);
						}

						return NProcess::NPlatform::fg_FindExecutable("colima");
					}
				)
			;
		}

		if (Executable.f_IsEmpty())
			co_return DMibErrorInstance("The colima CLI was not found");

		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable(Executable, fg_Move(_Arguments), fp_GetColimaAppRoot(), {});
		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_RunAsUser = User;
		LaunchParams.m_RunAsGroup = Group;
		fp_ApplyColimaLaunchEnvironment(LaunchParams);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_None);
		SimpleLaunch.m_LogName = fg_Move(_LogName);

		if (_bEndedAtShutdown)
			co_return co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch));

		co_return co_await fp_LaunchShortCommand(fg_Move(SimpleLaunch));
	}

	TCFuture<void> CAppManagerActor::fp_EnsureEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// The host data directory is private so other host users cannot access guest-created files such as set-user-ID executables. The
		// container uses its mounted view of the directory.
		if (fp_EnvironmentUsesHostDataDirectory(*_pEnvironment))
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [DataDirectory = fp_GetEnvironmentDataDirectory(*_pEnvironment)]()
						{
							if (!CFile::fs_FileExists(DataDirectory, EFileAttrib_Directory))
								CFile::fs_CreateDirectory(DataDirectory);
							CFile::fs_SetAttributes(DataDirectory, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);

							// Guest application accounts need to traverse the data root.
							if (!CFile::fs_FileExists(DataDirectory / "Root", EFileAttrib_Directory))
							{
								CFile::fs_CreateDirectory(DataDirectory / "Root");
								CFile::fs_SetAttributes
									(
										DataDirectory / "Root"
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
						}
					)
					% "Failed to create the environment data directory"
				)
			;

			co_return {};
		}

		CStr VolumeName = fp_GetEnvironmentDataVolumeName(*_pEnvironment);

		bool bColima = fp_UseOwnColimaSystem(_pEnvironment);

		// A named volume sits outside any encryption provided by the parent application's directory.
		if (!bColima && !_pEnvironment->m_Settings.m_ParentApplication.f_IsEmpty())
			co_return DMibErrorInstance("Environments with a parent application need the Colima container runtime on this host");

		CStr ImagePath;
		if (bColima)
			ImagePath = fp_GetEnvironmentDataVolumeImagePath(*_pEnvironment);

		if (!bColima)
		{
			CProcessLaunchActor::CSimpleLaunch SimpleLaunch
				(
					fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("volume", "inspect", VolumeName))
					, CProcessLaunchActor::ESimpleLaunchFlag_None
				)
			;
			SimpleLaunch.m_LogName = "Environment/{}/DataVolumeInspect"_f << _pEnvironment->m_Name;

			auto Result = co_await fp_LaunchShortCommand(SimpleLaunch).f_Wrap();
			if (Result && Result->m_ExitCode == 0)
				co_return {};
		}

		if (bColima)
		{
			co_await fp_PrepareColimaDataDirectory(_pEnvironment);

			// Share the image over virtiofs so the guest kernel handles ownership and permissions inside it.
			uint64 SizeGB = _pEnvironment->m_Settings.m_VMDataDiskGB ? _pEnvironment->m_Settings.m_VMDataDiskGB : 64;

			CStr MountPath = fp_GetEnvironmentDataVolumeMountPath(*_pEnvironment);

			// The volume scripts of the environments in the VM hold locks of their own, so the install of the XFS tools, whose package manager
			// refuses to run twice at once, takes a lock of the VM and checks for the tools again once it got it. An install that doesn't get the
			// lock within ten times mc_ShortCommandTimeout fails the start of the environment.
			CStr Script = fg_Format
				(
					"set -e\n"
					"Image={}\n"
					"Mount={}\n"
					"if [ ! -f \"$Image\" ]; then\n"
					"	if ! command -v mkfs.xfs >/dev/null 2>&1; then\n"
					"		exec 8>/run/malterlib-xfsprogs.lock\n"
					"		if ! flock -w {} 8; then\n"
					"			echo \"Another script installed the XFS tools for too long\" >&2\n"
					"			exit 1\n"
					"		fi\n"
					"		if ! command -v mkfs.xfs >/dev/null 2>&1; then\n"
					"			export DEBIAN_FRONTEND=noninteractive\n"
					"			apt-get update -q\n"
					"			apt-get install -q -y xfsprogs\n"
					"		fi\n"
					"		exec 8>&-\n"
					"	fi\n"
					"	rm -f \"$Image.tmp\"\n"
					"	truncate -s {}G \"$Image.tmp\"\n"
					"	mkfs.xfs -q \"$Image.tmp\"\n"
					"	mv \"$Image.tmp\" \"$Image\"\n"
					"fi\n"
					"mkdir -p \"$Mount\"\n"
					"if ! mountpoint -q \"$Mount\"; then\n"
					"	mount -t xfs -o loop \"$Image\" \"$Mount\"\n"
					"fi\n"
					, NStr::fg_StrEscapeBashSingleQuotes(ImagePath)
					, NStr::fg_StrEscapeBashSingleQuotes(MountPath)
					, (mc_ShortCommandTimeout * 10.0).f_ToIntRoundTowardZero()
					, SizeGB
				)
			;

			auto Result = co_await fp_RunColimaVMScript(fg_Move(Script), VolumeName, "Environment/{}/DataVolumeImage"_f << _pEnvironment->m_Name).f_Wrap();
			if (!Result)
				co_return DMibErrorInstance("Failed to prepare the data volume image '{}': {}"_f << ImagePath << Result.f_GetExceptionStr());
			if (Result->m_ExitCode != 0)
			{
				co_return DMibErrorInstance
					(
						"Preparing the data volume image '{}' failed with status {}: {}"_f << ImagePath << Result->m_ExitCode << CStr(Result->f_GetCombinedOut().f_Trim())
					)
				;
			}

			co_return {};
		}

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("volume", "create", VolumeName))
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/DataVolumeCreate"_f << _pEnvironment->m_Name;

		auto Result = co_await fp_LaunchShortCommand(SimpleLaunch).f_Wrap();

		if (!Result)
			co_return DMibErrorInstance("Failed to create the environment data volume '{}': {}"_f << VolumeName << Result.f_GetExceptionStr());

		co_return {};
	}

	// Reports whether the environment has runtime-managed storage. Colima counts the backing image or its temporary file on the host regardless
	// of mount state. An inspection error other than a missing named volume fails the check.
	TCFuture<bool> CAppManagerActor::fp_EnvironmentDataVolumeExists(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container || fp_EnvironmentUsesHostDataDirectory(*_pEnvironment))
			co_return false;

		if (fp_UseOwnColimaSystem(_pEnvironment))
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_return co_await
				(
					g_Dispatch(BlockingActorCheckout) / [ImagePath = fp_GetEnvironmentDataVolumeImagePath(*_pEnvironment)]()
					{
						return CFile::fs_FileExists(ImagePath) || CFile::fs_FileExists(ImagePath + ".tmp");
					}
				)
			;
		}

		auto ContainerSystemUse = co_await (fp_EnsureContainerSystem(_pEnvironment) % "Failed to start the container system");

		CStr VolumeName = fp_GetEnvironmentDataVolumeName(*_pEnvironment);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("volume", "inspect", VolumeName))
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/DataVolumeInspect"_f << _pEnvironment->m_Name;

		auto Result = co_await (fp_LaunchShortCommand(SimpleLaunch) % CStr("Failed to inspect the data volume '{}'"_f << VolumeName));
		if (Result.m_ExitCode == 0)
			co_return true;

		CStr ErrorOutput = CStr(Result.f_GetCombinedOut().f_Trim());
		if (fg_AppManager_ContainerVolumeErrorReportsMissing(fp_GetContainerRuntimeExecutable(_pEnvironment), ErrorOutput))
			co_return false;

		co_return DMibErrorInstance("Failed to inspect the data volume '{}': {}"_f << VolumeName << ErrorOutput);
	}

	// Deletes the data that a container runtime holds, as root, in a cleanup container. Called by fp_RunEnvironmentDataDeletion, which saves the
	// guard against starts right before, so the launch starts in the same actor turn. Returns true once the command was run.
	TCFuture<bool> CAppManagerActor::fp_DeleteEnvironmentDataInCleanupContainer(TCSharedPointer<CEnvironment> _pEnvironment, CStr _ContainerName, CStr _DataDirectory)
	{
		// The cleanup runs the configured image. When the runtime can't get it, the removal fails and keeps the data for a retry.
		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams
				(
					_pEnvironment
					, fg_CreateVector<CStr>
					(
						"run"
						, "--rm"
						, "--name"
						, _ContainerName
						, "--user"
						, "0:0"
						, "--network"
						, "none"
						, "--volume"
						, "{}:/Data"_f << _DataDirectory
						, "--entrypoint"
						, "rm"
						, _pEnvironment->m_Settings.m_ContainerImage
						, "-rf"
						, "/Data/Root"
					)
				)
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/DataDelete"_f << _pEnvironment->m_Name;

		// Deleting a large data tree can take long, so the deletion isn't bounded like the short runtime commands. Shutdown ends it, and the
		// cleanup container can then go on deleting, so a failure can leave the data partly deleted.
		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch)).f_Wrap();
		if (!Result)
		{
			co_return DMibErrorInstance
				(
					"Failed to delete the data of environment '{}', which can be partly deleted. Remove the environment again with --delete-application-data to finish: {}"_f
					<< _pEnvironment->m_Name
					<< Result.f_GetExceptionStr()
				)
			;
		}

		if (Result->m_ExitCode != 0)
		{
			co_return DMibErrorInstance
				(
					"Deleting the data of environment '{}' failed with status {}, and the data can be partly deleted. Remove the environment again with"
					" --delete-application-data to finish: {}"_f
					<< _pEnvironment->m_Name
					<< Result->m_ExitCode
					<< CStr(Result->f_GetCombinedOut().f_Trim())
				)
			;
		}

		co_return true;
	}

	// Removes the named data volume of the environment. Called by fp_RunEnvironmentDataDeletion, which saves the guard against starts right
	// before, so the launch starts in the same actor turn. Returns true once the command was run, and false when the volume was confirmed
	// missing, as for an environment that never started, since nothing was deleted then. A volume found missing once shutdown began can have
	// been deleted by the runtime after shutdown ended the command, so it counts as deleted.
	TCFuture<bool> CAppManagerActor::fp_DeleteEnvironmentNamedDataVolume(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		CStr VolumeName = fp_GetEnvironmentDataVolumeName(*_pEnvironment);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("volume", "rm", VolumeName))
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/DataVolumeRemove"_f << _pEnvironment->m_Name;

		// The runtime deletes the contents of the volume, which can take long for a large data tree, so the removal isn't bounded like the
		// short runtime commands. Shutdown ends it, and the runtime can then go on deleting, so the environment is kept for a removal that
		// finishes the job.
		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch)).f_Wrap();

		// Treat only a confirmed missing volume as successful removal after an error.
		if (!Result)
		{
			co_return DMibErrorInstance
				(
					"Failed to remove the data volume '{}', which can be partly removed. Remove the environment again with --delete-application-data to finish: {}"_f
					<< VolumeName
					<< Result.f_GetExceptionStr()
				)
			;
		}

		if (Result->m_ExitCode != 0)
		{
			CStr RuntimeExecutable = fp_GetContainerRuntimeExecutable(_pEnvironment);
			CStr ErrorOutput = CStr(Result->f_GetCombinedOut().f_Trim());
			bool bMissing = fg_AppManager_ContainerVolumeErrorReportsMissing(RuntimeExecutable, ErrorOutput);

			// Apple's volume rm reports a missing volume as a generic failure. Use volume inspect to distinguish it.
			if (!bMissing && RuntimeExecutable == "container")
			{
				CProcessLaunchActor::CSimpleLaunch InspectLaunch
					(
						fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("volume", "inspect", VolumeName))
						, CProcessLaunchActor::ESimpleLaunchFlag_None
					)
				;
				InspectLaunch.m_LogName = "Environment/{}/DataVolumeInspect"_f << _pEnvironment->m_Name;

				auto InspectResult = co_await fp_LaunchShortCommand(InspectLaunch).f_Wrap();
				if (!InspectResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to inspect the data volume '{}': {}", VolumeName, InspectResult.f_GetExceptionStr());
				else if (InspectResult->m_ExitCode != 0)
				{
					CStr InspectOutput = CStr(InspectResult->f_GetCombinedOut().f_Trim());
					bMissing = fg_AppManager_ContainerVolumeErrorReportsMissing(RuntimeExecutable, InspectOutput);
					if (bMissing)
						ErrorOutput = InspectOutput;
				}
			}

			// A runtime command that shutdown ends exits with an error status while the runtime can go on deleting the volume
			if (!bMissing)
			{
				co_return DMibErrorInstance
					(
						"Failed to remove the data volume '{}', which can be partly removed. Remove the environment again with --delete-application-data to finish: {}"_f
						<< VolumeName
						<< ErrorOutput
					)
				;
			}

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "The data volume '{}' was already removed: {}", VolumeName, ErrorOutput);

			co_return mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown;
		}

		co_return true;
	}

	// Deletes the Colima data volume image, which holds all the application data. Called by fp_RunEnvironmentDataDeletion, which saves the guard
	// against starts right before. Shutdown keeps the deletion from beginning until the blocking job deletes the image, and then this returns false,
	// as it does when neither image file exists, since nothing was deleted then.
	TCFuture<bool> CAppManagerActor::fp_DeleteEnvironmentDataVolumeImage(CStr _ImagePath)
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_return co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [ImagePath = _ImagePath, pAbort = mp_pAbortFileReplacements]() -> bool
					{
						if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							return false;

						bool bDeleted = false;
						if (CFile::fs_FileExists(ImagePath))
						{
							CFile::fs_DeleteFile(ImagePath);
							bDeleted = true;
						}
						if (CFile::fs_FileExists(ImagePath + ".tmp"))
						{
							CFile::fs_DeleteFile(ImagePath + ".tmp");
							bDeleted = true;
						}

						return bDeleted;
					}
				)
				% "Failed to remove the data volume image, so the application data is kept"
			)
		;
	}

	// Removes storage held by the runtime or removable only through it. The caller removes the remaining environment storage afterward. Each
	// deleting step runs through fp_RunEnvironmentDataDeletion, which records the guard against starts when the step begins and leaves it unset
	// when shutdown keeps the step from beginning or the step finds nothing to delete, and then the data is whole.
	TCFuture<void> CAppManagerActor::fp_RemoveEnvironmentDataVolume(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto fDeletionRefused = [this]
			{
				return mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown;
			}
		;

		// A short-lived cleanup container can delete files belonging to guest accounts that the host AppManager may not be able to remove. Links
		// resolve inside the cleanup container's own namespace, and rm does not follow them. The caller removes the environment's container
		// first and deletes the emptied data directory afterward.
		if (fp_EnvironmentUsesHostDataDirectory(*_pEnvironment))
		{
			CStr DataDirectory = fp_GetEnvironmentDataDirectory(*_pEnvironment);

			bool bHasRoot;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				bHasRoot = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [DataDirectory]()
						{
							return CFile::fs_FileExists(DataDirectory / "Root", EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link);
						}
					)
				;
			}

			if (!bHasRoot)
				co_return {};

			// Ending the command at shutdown leaves the container that the runtime runs for it deleting the data, so a cleanup container that an
			// earlier removal left is removed first, and the environment removal removes it before it drops the guard against starts. Removing
			// that container deletes no data, so shutdown during its removal keeps the deletion from beginning.
			CStr CleanupContainerName = fp_GetDataDeleteContainerName(_pEnvironment);
			auto RemoveCleanupResult = co_await fp_RemoveContainerNamed(_pEnvironment, CleanupContainerName).f_Wrap();
			if (fDeletionRefused())
			{
				if (!RemoveCleanupResult)
				{
					DMibLogWithCategory
						(
							Malterlib/Cloud/AppManager
							, Info
							, "Failed to remove the container deleting the data of environment '{}' at shutdown: {}"
							, _pEnvironment->m_Name
							, RemoveCleanupResult.f_GetExceptionStr()
						)
					;
				}

				co_return {};
			}

			if (!RemoveCleanupResult)
				co_return RemoveCleanupResult.f_GetException();

			co_await fp_RunEnvironmentDataDeletion
				(
					_pEnvironment
					, [this, _pEnvironment, CleanupContainerName, DataDirectory]
					{
						return fp_DeleteEnvironmentDataInCleanupContainer(_pEnvironment, CleanupContainerName, DataDirectory);
					}
				)
			;

			co_return {};
		}

		// Colima uses a backing image instead of a named volume.
		if (!fp_UseOwnColimaSystem(_pEnvironment))
		{
			co_await fp_RunEnvironmentDataDeletion
				(
					_pEnvironment
					, [this, _pEnvironment]
					{
						return fp_DeleteEnvironmentNamedDataVolume(_pEnvironment);
					}
				)
			;

			co_return {};
		}

		// Keep the backing image if a running Colima VM cannot unmount it. An active mount can survive deleting the host path and be reused by
		// an environment re-added with the same name. A stopped VM has no mount to release.
		CStr ImagePath = fp_GetEnvironmentDataVolumeImagePath(*_pEnvironment);
		CStr MountPath = fp_GetEnvironmentDataVolumeMountPath(*_pEnvironment);

		auto UnmountResult = co_await fp_RunColimaVMScript
			(
				fg_Format
				(
					"Mount={}\n"
					"if mountpoint -q \"$Mount\" && ! umount \"$Mount\"; then\n"
					"	echo MalterlibDataVolumeStillMounted\n"
					"	exit 1\n"
					"fi\n"
					"rmdir \"$Mount\" 2>/dev/null || true\n"
					, NStr::fg_StrEscapeBashSingleQuotes(MountPath)
				)
				, fp_GetEnvironmentDataVolumeName(*_pEnvironment)
				, "Environment/{}/DataVolumeUnmount"_f << _pEnvironment->m_Name
			)
			.f_Wrap()
		;

		// Shutdown ends the unmount, which then fails, and keeps the deletion from beginning
		if (fDeletionRefused())
			co_return {};

		if (UnmountResult && UnmountResult->m_ExitCode != 0 && UnmountResult->f_GetStdOut().f_Find("MalterlibDataVolumeStillMounted") >= 0)
		{
			co_return DMibErrorInstance
				(
					"The data volume image of environment '{}' is still mounted in the colima virtual machine, so it is kept: {}"_f
					<< _pEnvironment->m_Name
					<< CStr(UnmountResult->f_GetCombinedOut().f_Trim())
				)
			;
		}

		// A failing script may never reach the VM. Keep the image if colima status succeeds because the VM may still hold the mount.
		// Deletion proceeds on a failed status check, which can leave the VM's state uncertain.
		if (!UnmountResult || UnmountResult->m_ExitCode != 0)
		{
			CStr UnmountError = UnmountResult ? CStr(UnmountResult->f_GetCombinedOut().f_Trim()) : UnmountResult.f_GetExceptionStr();

			auto StatusResult = co_await fp_RunColima(fg_CreateVector<CStr>("status"), "Environment/{}/DataVolumeUnmountStatus"_f << _pEnvironment->m_Name, false).f_Wrap();
			if (fDeletionRefused())
				co_return {};

			if (StatusResult && StatusResult->m_ExitCode == 0)
			{
				co_return DMibErrorInstance
					(
						"Failed to unmount the data volume image of environment '{}' in the running colima virtual machine, so it is kept: {}"_f << _pEnvironment->m_Name << UnmountError
					)
				;
			}

			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Info
					, "Failed to unmount the data volume image of environment '{}', whose colima virtual machine is not running: {}"
					, _pEnvironment->m_Name
					, UnmountError
				)
			;
		}

		co_await fp_RunEnvironmentDataDeletion
			(
				_pEnvironment
				, [this, ImagePath]
				{
					return fp_DeleteEnvironmentDataVolumeImage(ImagePath);
				}
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_RemoveEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_ContainerFingerprint.f_IsEmpty())
			co_return {};

		co_return co_await fp_RemoveEnvironmentContainerByName(_pEnvironment);
	}

	TCFuture<void> CAppManagerActor::fp_RemoveEnvironmentContainerByName(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		co_return co_await fp_RemoveContainerNamed(_pEnvironment, fp_GetContainerName(_pEnvironment));
	}

	TCFuture<void> CAppManagerActor::fp_RemoveContainerNamed(TCSharedPointer<CEnvironment> _pEnvironment, CStr _ContainerName)
	{
		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("rm", "--force", _ContainerName))
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/ContainerRemove"_f << _pEnvironment->m_Name;

		// The runtime deletes the writable layer of the container before the removal returns, which can take long for a large layer, so the
		// removal isn't bounded like the short runtime commands. Shutdown ends it.
		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch)).f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return {};

		// A surviving container would keep its old launch identity after the caller records a new one.
		if (Result && fg_AppManager_ContainerErrorReportsMissing(fp_GetContainerRuntimeExecutable(_pEnvironment), Result->f_GetErrorOut()))
			co_return {};

		co_return DMibErrorInstance("Failed to remove container '{}': {}"_f << _ContainerName << (Result ? CStr(Result->f_GetErrorOut().f_Trim()) : Result.f_GetExceptionStr()));
	}

	TCFuture<void> CAppManagerActor::fp_StopEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_ContainerFingerprint.f_IsEmpty())
			co_return {};

		// The VM stops or boots with every container in it stopped, and its container runtime may not answer meanwhile. Containers are created
		// without a restart policy, so booting the VM doesn't start them.
		if (mp_bColimaSystemStopped && fp_UseOwnColimaSystem(_pEnvironment))
			co_return {};

		CStr ContainerName = fp_GetContainerName(_pEnvironment);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("stop", ContainerName))
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/ContainerStop"_f << _pEnvironment->m_Name;

		// The runtime waits for the stop grace period that the container is configured with, which can be longer than a minute. Shutdown bounds
		// the graceful stop of the environment itself and force-stops it at its deadline, so there only a runtime that doesn't answer is cut.
		fp64 StopTimeout = (mp_bStoppingApp || mp_State.m_bStoppingApp) ? mc_ShortCommandTimeout : 60.0 * 60.0;
		auto Result = co_await fp_LaunchShortCommand(SimpleLaunch, StopTimeout).f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return {};

		if (co_await fp_OwnContainerSystemStopped(_pEnvironment))
			co_return {};

		// Stopping a nonexistent container also fails. When the runtime is unreachable both commands fail, so only an explicit missing-container
		// report counts as stopped.
		if
		(
			!co_await fp_EnvironmentContainerExists(_pEnvironment)
			&& Result
			&& fg_AppManager_ContainerErrorReportsMissing(fp_GetContainerRuntimeExecutable(_pEnvironment), Result->f_GetErrorOut())
		)
		{
			co_return {};
		}

		co_return DMibErrorInstance("Failed to stop container '{}': {}"_f << ContainerName << (Result ? CStr(Result->f_GetErrorOut().f_Trim()) : Result.f_GetExceptionStr()));
	}

	// Skip the grace period so guest processes cannot extend shutdown by using it. The kill runs at shutdown, so the command ends at its force-stop
	// deadline.
	TCFuture<void> CAppManagerActor::fp_KillEnvironmentContainer(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_ContainerFingerprint.f_IsEmpty())
			co_return {};

		CStr ContainerName = fp_GetContainerName(_pEnvironment);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("kill", ContainerName))
				, CProcessLaunchActor::ESimpleLaunchFlag_None
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/ContainerKill"_f << _pEnvironment->m_Name;

		auto Result = co_await fp_LaunchShortCommand(SimpleLaunch, fg_Min(mc_ShortCommandTimeout, fp_ShutdownForceStopTimeLeft()));
		if (Result.m_ExitCode != 0)
			co_return DMibErrorInstance("Failed to kill container '{}': {}"_f << ContainerName << Result.f_GetErrorOut().f_Trim());

		co_return {};
	}

	// Treats a completed colima status with a nonzero exit or a missing Apple Container launchd service as a stopped runtime. An ordinary stop
	// can then succeed without starting it.
	TCFuture<bool> CAppManagerActor::fp_OwnContainerSystemStopped(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// Colima status can fail while the VM is running if the runtime lookup fails.
		if (fp_UseOwnColimaSystem(_pEnvironment))
		{
			auto Status = co_await fp_RunColima(fg_CreateVector<CStr>("status"), "Environment/{}/ContainerSystemStatus"_f << _pEnvironment->m_Name, false).f_Wrap();
			co_return Status && Status->m_ExitCode != 0;
		}

		if (fp_GetContainerRuntimeExecutable(_pEnvironment) != "container" || !fp_UseOwnAppleContainerSystem())
			co_return false;

		// Only a loaded API service can run the containers.
		constexpr uint32 c_LaunchctlServiceNotFound = 113;

		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable
			(
				"/bin/launchctl"
				, fg_CreateVector<CStr>("print", "system/com.apple.container.apiserver")
				, mp_State.m_RootDirectory
				, {}
			)
		;
		LaunchParams.m_bMergeEnvironment = true;

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_None);
		SimpleLaunch.m_LogName = "Environment/{}/ContainerSystemStatus"_f << _pEnvironment->m_Name;

		auto Result = co_await fp_LaunchShortCommand(SimpleLaunch).f_Wrap();

		co_return Result && Result->m_ExitCode == c_LaunchctlServiceNotFound;
	}

	TCFuture<bool> CAppManagerActor::fp_EnvironmentContainerExists(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		CStr ContainerName = fp_GetContainerName(_pEnvironment);

		// Docker's generic inspect also matches images, networks and volumes. Inspect containers specifically so a resource sharing the name
		// does not count as a container.
		TCVector<CStr> Arguments;
		if (fp_GetContainerRuntimeExecutable(_pEnvironment) == "container")
			Arguments = fg_CreateVector<CStr>("inspect", ContainerName);
		else
			Arguments = fg_CreateVector<CStr>("container", "inspect", ContainerName);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch(fp_BuildContainerCommandParams(_pEnvironment, fg_Move(Arguments)), CProcessLaunchActor::ESimpleLaunchFlag_None);
		SimpleLaunch.m_LogName = "Environment/{}/ContainerInspect"_f << _pEnvironment->m_Name;

		auto Result = co_await fp_LaunchShortCommand(SimpleLaunch).f_Wrap();

		// A failed inspection counts as a missing container. The removal that follows fails as well unless the runtime recovers in between, and
		// recreating the container discards only its file system outside the storage.
		co_return Result && Result->m_ExitCode == 0;
	}

	TCFuture<void> CAppManagerActor::fp_PullEnvironmentContainerImage(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		TCVector<CStr> Arguments;
		if (fp_GetContainerRuntimeExecutable(_pEnvironment) == "container")
			Arguments = fg_CreateVector<CStr>("image", "pull", _pEnvironment->m_Settings.m_ContainerImage);
		else
			Arguments = fg_CreateVector<CStr>("pull", _pEnvironment->m_Settings.m_ContainerImage);

		CProcessLaunchActor::CSimpleLaunch SimpleLaunch
			(
				fp_BuildContainerCommandParams(_pEnvironment, fg_Move(Arguments))
				, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
			)
		;
		SimpleLaunch.m_LogName = "Environment/{}/ContainerPull"_f << _pEnvironment->m_Name;

		// The pull has no deadline, since none tells a slow pull of a large image from a stalled one: the registry and the network make progress.
		// A restart of the Colima VM waits for the uses of the pulls in progress, and shutdown ends the pull.
		auto Result = co_await fp_LaunchSimpleEndedAtShutdown(fg_Move(SimpleLaunch)).f_Wrap();

		if (!Result)
			co_return DMibErrorInstance("Failed to pull image '{}': {}"_f << _pEnvironment->m_Settings.m_ContainerImage << Result.f_GetExceptionStr());

		co_return {};
	}
}
