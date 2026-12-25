// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/UUID>
#include <Mib/Daemon/Daemon>
#include <Mib/Encoding/EJson>
#include <Mib/File/File>
#include <Mib/Process/Platform>
#include <Mib/Process/ProcessLaunchActor>
#include <Mib/Test/Exception>

#ifndef DPlatformFamily_Windows
#	include <signal.h>
#endif

using namespace NMib;
using namespace NMib::NConcurrency;
using namespace NMib::NContainer;
using namespace NMib::NDaemon;
using namespace NMib::NEncoding;
using namespace NMib::NFile;
using namespace NMib::NProcess;
using namespace NMib::NStr;
using namespace NMib::NTest;

// Futures need a type with linkage
struct CDaemonServiceInfo
{
	umint m_ProcessID = 0;
	fp64 m_MaxShutdownTime = 0.0;
};

namespace
{
	fp64 g_Timeout = 60.0 * gc_TimeoutMultiplier;

	struct CDaemonService_Tests : public NMib::NTest::CTest
	{
		void f_DoTests();

	private:
		static TCFuture<CProcessLaunchActor::CSimpleLaunchResult> fsp_Launch(CStr _Directory, TCVector<CStr> _Params);
		static TCFuture<void> fsp_LaunchSuccessfully(CStr _Directory, TCVector<CStr> _Params);
		static TCFuture<CDaemonServiceInfo> fsp_WaitForDaemon(CStr _Directory);
		static TCFuture<bool> fsp_WaitForExit(umint _ProcessID);
	};

	TCFuture<CProcessLaunchActor::CSimpleLaunchResult> CDaemonService_Tests::fsp_Launch(CStr _Directory, TCVector<CStr> _Params)
	{
		co_return co_await CProcessLaunchActor::fs_LaunchSimple(CProcessLaunchActor::CSimpleLaunch(_Directory / "TestApp", _Params, _Directory, CProcessLaunchActor::ESimpleLaunchFlag_None))
			.f_Timeout(g_Timeout, "Timed out waiting for {vs}"_f << _Params)
		;
	}

	TCFuture<void> CDaemonService_Tests::fsp_LaunchSuccessfully(CStr _Directory, TCVector<CStr> _Params)
	{
		auto Result = co_await fsp_Launch(_Directory, _Params);
		if (Result.m_ExitCode != 0)
			co_return DMibErrorInstance("{vs} failed with {}: {}"_f << _Params << Result.m_ExitCode << Result.f_GetCombinedOut());

		co_return {};
	}

	// A service manager reports that it started the daemon before the daemon accepts commands.
	TCFuture<CDaemonServiceInfo> CDaemonService_Tests::fsp_WaitForDaemon(CStr _Directory)
	{
		NTime::CStopwatch Stopwatch{true};
		while (true)
		{
			auto Result = co_await fsp_Launch(_Directory, {"--get-daemon-info", "--no-color"});
			if (Result.m_ExitCode == 0)
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Error parsing daemon info");
				CEJsonSorted Info = CEJsonSorted::fs_FromString(Result.f_GetStdOut());

				co_return CDaemonServiceInfo{.m_ProcessID = umint(Info["ProcessID"].f_Integer()), .m_MaxShutdownTime = Info["MaxShutdownTime"].f_AsFloat()};
			}

			if (Stopwatch.f_GetTime() > g_Timeout)
				co_return DMibErrorInstance("The daemon does not run: {}"_f << Result.f_GetCombinedOut());

			co_await fg_Timeout(0.1);
		}
	}

	// Windows reports a stopped service before its process is gone.
	TCFuture<bool> CDaemonService_Tests::fsp_WaitForExit(umint _ProcessID)
	{
		for (NTime::CStopwatch Stopwatch{true}; NProcess::NPlatform::fg_Process_IsRunning(_ProcessID);)
		{
			if (Stopwatch.f_GetTime() > g_Timeout)
				co_return false;

			co_await fg_Timeout(0.01);
		}

		co_return true;
	}

	void CDaemonService_Tests::f_DoTests()
	{
		DMibTestSuite(CTestCategory("General") << CTestGroup("SuperUser")) -> TCFuture<void>
		{
			// Containers without a service manager
			if (!(CDaemon::fs_SupportedFeatures() & EDaemonFeature_GlobalDaemon))
				co_return {};

			CStr ProgramDirectory = CFile::fs_GetProgramDirectory();
			CStr Directory = ProgramDirectory / "DaemonServiceTests";
			fg_TestAddCleanupPath(Directory);

			// The same names each time let a run remove the services that an aborted run left installed. systemd refuses the sixth start of a
			// service within ten seconds, so each part of the test has a service of its own
			CStr DaemonName
				= "MalterlibTestService_" + NCryptography::fg_GetHashedUuidString(ProgramDirectory, NCryptography::CUniversallyUniqueIdentifier("{3C1B7F0E-54B3-4E0B-9E1C-0F6B0F3C8D52}"))
			;
			CStr RunAsDaemonName = DaemonName + "_RunAs";

#ifdef DPlatformFamily_Linux
			// Removing a daemon leaves the directory of its pid file
			fg_TestAddCleanupPath(CStr("/var/run/malterlib-daemon") / DaemonName);
			fg_TestAddCleanupPath(CStr("/var/run/malterlib-daemon") / RunAsDaemonName);
#endif

			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [=]
						{
							CFile::fs_CreateDirectory(Directory);
							CFile::fs_DiffCopyFileOrDirectory(ProgramDirectory / "TestApps/TestApp", Directory, nullptr);
						}
					)
				;
			}

			for (auto &Name : {DaemonName, RunAsDaemonName})
				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-remove", "--mode", "global", Name});

			auto RemoveDaemons = co_await fg_AsyncDestroy
				(
					[=]() -> TCFuture<void>
					{
						// The frame outlives this function object
						CStr RemoveDirectory = Directory;
						TCVector<CStr> Names{DaemonName, RunAsDaemonName};

						for (auto &Name : Names)
							co_await fsp_LaunchSuccessfully(RemoveDirectory, {"--daemon-remove", "--mode", "global", Name}).f_Wrap() > fg_LogError("Test", "Failed to remove a test daemon");
						co_return {};
					}
				)
			;

			auto fRemove = [&](umint _ProcessID) -> TCUnsafeFuture<void>
				{
					co_await fsp_LaunchSuccessfully(Directory, {"--daemon-remove"});
					bool bRemoved = co_await fsp_WaitForExit(_ProcessID);
					DMibExpectTrue(bRemoved);

					auto Exists = co_await fsp_Launch(Directory, {"--daemon-exists"});
					DMibExpect(Exists.m_ExitCode, ==, 1u);

					co_return {};
				}
			;

			{
				DMibTestPath("Default User");

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-add", "--mode", "global", "--max-shutdown-time=50", DaemonName});

				auto Added = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(Added.m_MaxShutdownTime, ==, 50.0);

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-update", "--max-shutdown-time=40"});

				auto Updated = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(Updated.m_ProcessID, ==, Added.m_ProcessID);
				DMibExpect(Updated.m_MaxShutdownTime, ==, 50.0);

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-restart"});
				bool bRestarted = co_await fsp_WaitForExit(Added.m_ProcessID);
				DMibExpectTrue(bRestarted);

				auto Restarted = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(Restarted.m_ProcessID, !=, Added.m_ProcessID);
				DMibExpect(Restarted.m_MaxShutdownTime, ==, 40.0);

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-stop"});
				bool bStopped = co_await fsp_WaitForExit(Restarted.m_ProcessID);
				DMibExpectTrue(bStopped);

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-start"});

				auto Started = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(Started.m_MaxShutdownTime, ==, 40.0);

#ifndef DPlatformFamily_Windows
				// Some service managers start a crashed daemon again, the others when they are told to
				DMibExpect(kill(pid_t(Started.m_ProcessID), SIGKILL), ==, 0);
				bool bKilled = co_await fsp_WaitForExit(Started.m_ProcessID);
				DMibExpectTrue(bKilled);

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-start"});

				auto StartedAfterCrash = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(StartedAfterCrash.m_ProcessID, !=, Started.m_ProcessID);
				Started = StartedAfterCrash;
#endif

				co_await fRemove(Started.m_ProcessID);
			}
#ifndef DPlatformFamily_Windows
			{
				DMibTestPath("With User And Group");

				CStr User = NSys::fg_UserManagement_GetProcessRealUserName();
				CStr Group = NSys::fg_UserManagement_GetProcessRealGroupName();

				co_await fsp_LaunchSuccessfully(Directory, {"--daemon-add", "--mode", "global", "--run-as-user", User, "--run-as-group", Group, RunAsDaemonName});

				auto Added = co_await fsp_WaitForDaemon(Directory);
				DMibExpect(Added.m_MaxShutdownTime, ==, 40.0);

				co_await fRemove(Added.m_ProcessID);
			}
#endif

			co_return {};
		};
	}

	DMibTestRegister(CDaemonService_Tests, Malterlib::Cloud);
}
