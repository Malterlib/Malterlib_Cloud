// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/LogError>
#include <Mib/String/MultiReplace>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	namespace
	{
		constexpr ch8 const gc_AppleContainerApiServerPlist[] =
			{
#embed "../Scripts/AppleContainer_ApiServer.plist"
				, '\0'
			}
		;
	}

	NStr::CStr fg_AppManager_BuildAppleContainerApiServerPlist(NStr::CStr const &_ApiServer, NStr::CStr const &_AppRoot, NStr::CStr const &_InstallRoot)
	{
		using namespace NMib::NStr;

		auto fEscapeXml = [](CStr const &_Text)
			{
				return _Text.f_Replace("&", "&amp;").f_Replace("<", "&lt;");
			}
		;

		TCMultiReplace<true> Values
			(
				{
					{"@ApiServer@", fEscapeXml(_ApiServer)}
					, {"@AppRoot@", fEscapeXml(_AppRoot)}
					, {"@InstallRoot@", fEscapeXml(_InstallRoot)}
					, {"@LogRoot@", fEscapeXml(_AppRoot + "/logs")}
				}
			)
		;

		return Values.f_Replace(gc_AppleContainerApiServerPlist);
	}
}

#ifdef DPlatformFamily_macOS

namespace NMib::NCloud::NAppManager
{
	CAppleContainerSystemActor::CAppleContainerSystemActor(CStr const &_AppRoot, TCActor<CProcessLauncherActor> const &_Launcher)
		: mp_AppRoot(_AppRoot)
		, mp_Launcher(_Launcher)
	{
	}

	void CAppleContainerSystemActor::fs_ApplyLaunchEnvironment(CProcessLaunchParams &_LaunchParams, CStr const &_AppRoot)
	{
		_LaunchParams.m_Environment["CONTAINER_APP_ROOT"] = _AppRoot;
		_LaunchParams.m_Environment["PATH"] = CProcessLauncherActor::fs_PathWithLocalTools(fg_GetSys()->f_GetEnvironmentVariable("PATH"));
	}

	TCFuture<void> CAppleContainerSystemActor::f_EnsureStarted(bool _bRemoveReplacedImages)
	{
		if (mp_bReady)
			co_return {};

		if (mp_bStarting)
			co_return co_await mp_OnStarted.f_Insert().f_Future();

		mp_bStarting = true;

		auto Result = co_await fp_Start(_bRemoveReplacedImages).f_Wrap();

		mp_bStarting = false;
		mp_bReady = !!Result;

		auto Waiters = fg_Move(mp_OnStarted);
		for (auto &Promise : Waiters)
			Promise.f_SetResult(fg_TempCopy(Result));

		co_return Result;
	}

	TCFuture<void> CAppleContainerSystemActor::fp_Start(bool _bRemoveReplacedImages)
	{
		CPrepared Prepared;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Prepared = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AppRoot = mp_AppRoot]
					{
						return fsp_Prepare(AppRoot);
					}
				)
			;
		}

		if (!Prepared.m_Error.f_IsEmpty())
			co_return DMibErrorInstance("Failed to start the AppManager container system: {}"_f << Prepared.m_Error);

		// Reload the service after a tools upgrade so a loaded API server cannot keep running against replaced files.
		if (!Prepared.m_Plist.f_IsEmpty())
		{
			co_await fp_UnloadService();
			co_await fp_UnloadHelpers();

			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [PlistFile = Prepared.m_PlistFile, Plist = Prepared.m_Plist]
					{
						CFile::fs_WriteStringToFile(PlistFile, Plist);
					}
				)
			;
		}

		co_await fp_StartService(Prepared.m_PlistFile);

		if (!Prepared.m_bKernelInstalled)
			co_await fp_InstallKernel();

		if (_bRemoveReplacedImages)
			co_await fp_RemoveReplacedImages();

		co_return {};
	}

	// Resolve the real executable path before launchd validates the service signature.
	CStr CAppleContainerSystemActor::fsp_FindExecutable()
	{
		CStr Executable;
		for (auto &Candidate : {gc_Str<"/usr/local/bin/container">.m_Str, gc_Str<"/opt/homebrew/bin/container">.m_Str})
		{
			if (CFile::fs_FileExists(Candidate))
			{
				Executable = Candidate;
				break;
			}
		}

		if (Executable.f_IsEmpty())
			Executable = NProcess::NPlatform::fg_FindExecutable("container");

		// A failed executable lookup returns the original name. Check for a usable path before treating it as found.
		if (!CFile::fs_IsPathAbsolute(Executable))
			return {};

		for (aint Depth = 0; Depth < 16 && !Executable.f_IsEmpty() && CFile::fs_FileExists(Executable, EFileAttrib_Link); ++Depth)
		{
			CStr Target = CFile::fs_ResolveSymbolicLink(Executable);
			if (!Target.f_StartsWith("/"))
				Target = CFile::fs_GetPath(Executable) / Target;
			Executable = Target;
		}

		return Executable;
	}

	CStr CAppleContainerSystemActor::fsp_KernelMarkerFile(CStr const &_AppRoot)
	{
		return _AppRoot / ".MalterlibKernelInstalled";
	}

	auto CAppleContainerSystemActor::fsp_Prepare(CStr const &_AppRoot) -> CPrepared
	{
		CPrepared Prepared;

		CStr Executable = fsp_FindExecutable();
		if (Executable.f_IsEmpty())
		{
			Prepared.m_Error = "The Apple container CLI was not found";
			return Prepared;
		}

		CStr BinaryDirectory = CFile::fs_GetPath(Executable);
		CStr ApiServer = BinaryDirectory / "container-apiserver";
		if (!CFile::fs_FileExists(ApiServer))
		{
			Prepared.m_Error = "Could not find container-apiserver beside '{}'"_f << Executable;
			return Prepared;
		}

		// Restrict access to the data root because the runtime creates volumes whose contents may otherwise be readable by other host
		// users.
		CFile::fs_CreateDirectory(_AppRoot);
		CFile::fs_SetAttributes(_AppRoot, EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute);
		CFile::fs_CreateDirectory(_AppRoot / "apiserver");
		CFile::fs_CreateDirectory(_AppRoot / "logs");

		Prepared.m_PlistFile = _AppRoot / "apiserver" / "apiserver.plist";

		CStr Plist = "{}<!-- {} -->\n"_f << fg_AppManager_BuildAppleContainerApiServerPlist(ApiServer, _AppRoot, CFile::fs_GetPath(BinaryDirectory)) << CFile::fs_GetWriteTime(ApiServer);
		if (!CFile::fs_FileExists(Prepared.m_PlistFile))
			CFile::fs_WriteStringToFile(Prepared.m_PlistFile, Plist);
		else if (CFile::fs_ReadStringFromFile(Prepared.m_PlistFile, true) != Plist)
			Prepared.m_Plist = fg_Move(Plist);

		Prepared.m_bKernelInstalled = CFile::fs_FileExists(fsp_KernelMarkerFile(_AppRoot));

		return Prepared;
	}

	auto CAppleContainerSystemActor::fp_Launchctl(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CProcessLaunchActor::CSimpleLaunchResult>
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("/bin/launchctl", fg_Move(_Arguments), CFile::fs_GetPath(mp_AppRoot), {});
		LaunchParams.m_bMergeEnvironment = true;

		CProcessLaunchActor::CSimpleLaunch Launch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_None);
		Launch.m_LogName = _LogName;

		co_return co_await mp_Launcher(&CProcessLauncherActor::f_LaunchShortCommand, fg_Move(Launch), CProcessLauncherActor::mc_ShortCommandTimeout);
	}

	auto CAppleContainerSystemActor::fp_ContainerCommand(TCVector<CStr> &&_Arguments, CStr const &_LogName) const -> CProcessLaunchActor::CSimpleLaunch
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable("container", fg_Move(_Arguments), CFile::fs_GetPath(mp_AppRoot), {});
		LaunchParams.m_bAllowExecutableLocate = true;
		LaunchParams.m_bMergeEnvironment = true;
		fs_ApplyLaunchEnvironment(LaunchParams, mp_AppRoot);

		CProcessLaunchActor::CSimpleLaunch Launch(LaunchParams, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode);
		Launch.m_LogName = _LogName;

		return Launch;
	}

	TCFuture<void> CAppleContainerSystemActor::fp_UnloadService()
	{
		co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);
		co_await fp_Launchctl(fg_CreateVector<CStr>("bootout", "system/com.apple.container.apiserver"), "AppleContainer/Launchctl").f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to unload the Apple container API service")
		;
		co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);

		co_return {};
	}

	// Unload the service's launchd helpers as well. They remain registered separately and can retain the old tools after an upgrade.
	TCFuture<void> CAppleContainerSystemActor::fp_UnloadHelpers()
	{
		auto Jobs = co_await fp_Launchctl(fg_CreateVector<CStr>("list"), "AppleContainer/Launchctl").f_Wrap();
		if (!Jobs)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to list the helpers of the Apple container API service: {}", Jobs.f_GetExceptionStr());

			co_return {};
		}

		for (auto &Line : Jobs->f_GetStdOut().f_SplitLine())
		{
			CStr Label = Line.f_Extract(Line.f_FindCharsReverse("\t") + 1);
			if (!Label.f_StartsWith("com.apple.container."))
				continue;

			co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);
			co_await fp_Launchctl(fg_CreateVector<CStr>("bootout", "system/" + Label), "AppleContainer/Launchctl").f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to unload a helper of the Apple container API service")
			;
		}

		co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);

		co_return {};
	}

	// Probe the service even if bootstrap reports a failure. The system service can outlive AppManager and may already be loaded.
	TCFuture<void> CAppleContainerSystemActor::fp_StartService(CStr _PlistFile)
	{
		constexpr aint c_nAttempts = 6;
		constexpr aint c_iReloadAttempt = 3;

		auto fBootstrap = [&]
			{
				return fp_Launchctl(fg_CreateVector<CStr>("bootstrap", "system", _PlistFile), "AppleContainer/Launchctl");
			}
		;

		co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);
		co_await fBootstrap().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to load the Apple container API service");

		CStr LastError;
		for (aint iAttempt = 0; iAttempt < c_nAttempts; ++iAttempt)
		{
			if (iAttempt != 0 && iAttempt != c_iReloadAttempt)
				co_await fg_Timeout(2.0);

			co_await mp_Launcher(&CProcessLauncherActor::f_CheckLaunchesNotEnded);

			if (iAttempt == c_iReloadAttempt)
			{
				co_await fp_UnloadService();
				co_await fBootstrap().f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to load the Apple container API service again");
			}

			// Bound each health check because a service that connects without replying can hold every environment start waiting for it.
			auto Health = co_await mp_Launcher
				(
					&CProcessLauncherActor::f_LaunchShortCommand
					, fp_ContainerCommand(fg_CreateVector<CStr>("list"), "AppleContainer/HealthCheck")
					, CProcessLauncherActor::mc_ShortCommandTimeout
				)
				.f_Wrap()
			;
			if (Health)
				co_return {};

			LastError = Health.f_GetExceptionStr();
		}

		CStr LogTail;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			LogTail = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [AppRoot = mp_AppRoot]
					{
						return fsp_ReadLogTail(AppRoot);
					}
				)
			;
		}

		if (LogTail.f_IsEmpty())
			co_return DMibErrorInstance("Failed to start the AppManager container system: {}"_f << LastError);

		co_return DMibErrorInstance("Failed to start the AppManager container system: {}\nAPI server log tail:\n{}"_f << LastError << LogTail);
	}

	CStr CAppleContainerSystemActor::fsp_ReadLogTail(CStr const &_AppRoot)
	{
		constexpr umint c_MaxTailLen = 4096;

		try
		{
			CStr LogFile = _AppRoot / "logs" / "container-apiserver.log";
			if (!CFile::fs_FileExists(LogFile))
				return {};

			CStr Contents = CFile::fs_ReadStringFromFile(LogFile);
			if (Contents.f_GetLen() <= c_MaxTailLen)
				return Contents;

			CStr Tail = Contents.f_Extract(Contents.f_GetLen() - c_MaxTailLen);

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

	TCFuture<void> CAppleContainerSystemActor::fp_InstallKernel()
	{
		co_await
			(
				mp_Launcher
				(
					&CProcessLauncherActor::f_LaunchEndedAtShutdown
					, fp_ContainerCommand(fg_CreateVector<CStr>("system", "kernel", "set", "--recommended", "--force"), "AppleContainer/KernelInstall")
				)
				% "Failed to install the default container kernel"
			)
		;

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				g_Dispatch(BlockingActorCheckout) / [KernelMarkerFile = fsp_KernelMarkerFile(mp_AppRoot)]
				{
					CFile::fs_WriteStringToFile(KernelMarkerFile, "installed");
				}
			)
		;

		co_return {};
	}

	TCFuture<void> CAppleContainerSystemActor::fp_RemoveReplacedImages()
	{
		co_await mp_Launcher
			(
				&CProcessLauncherActor::f_LaunchShortCommand
				, fp_ContainerCommand(fg_CreateVector<CStr>("image", "prune"), "AppleContainer/ImagePrune")
				, CProcessLauncherActor::mc_ShortCommandTimeout
			)
			.f_Wrap()
			> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to remove untagged images from the Apple container runtime")
		;

		co_return {};
	}

	// Report stopped only when launchd says the service is absent. Other failures leave its state uncertain.
	TCFuture<bool> CAppleContainerSystemActor::f_IsStopped(CStr _LogName)
	{
		constexpr uint32 c_LaunchctlServiceNotFound = 113;

		auto Result = co_await fp_Launchctl(fg_CreateVector<CStr>("print", "system/com.apple.container.apiserver"), _LogName).f_Wrap();

		co_return Result && Result->m_ExitCode == c_LaunchctlServiceNotFound;
	}
}

#endif
