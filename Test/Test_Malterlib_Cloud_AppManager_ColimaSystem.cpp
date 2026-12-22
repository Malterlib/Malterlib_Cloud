// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Test_Malterlib_Cloud_AppManager.h"
#include "../Apps/AppManager/Source/EnvironmentTypes/Malterlib_Cloud_App_AppManager_ColimaSystem.h"

using namespace NMib::NCloud::NAppManager;

static fp64 gs_ColimaTimeout = 60.0 * NTest::gc_TimeoutMultiplier;

namespace
{
	struct CFakeColimaLauncher : public CProcessLauncherActor
	{
		TCFuture<CLaunchResult> f_LaunchEndedAtShutdown(CLaunch _Launch) override;
		TCFuture<CLaunchResult> f_LaunchShortCommand(CLaunch _Launch, fp64 _Timeout) override;

		TCFuture<TCVector<CStr>> f_TakeCommands();
		TCFuture<CStr> f_GetStartParameters();
		TCFuture<void> f_SetStatusFails(bool _bFails);
		TCFuture<void> f_SetStartFails();
		TCFuture<void> f_HoldNext(CStr _Command);
		TCFuture<void> f_WaitForHeld();
		TCFuture<void> f_ReleaseHeld();

	private:
		TCFuture<CLaunchResult> fp_Run(CLaunch _Launch);

		TCVector<CStr> mp_Commands;
		CStr mp_StartParameters; // Of the latest start
		CStr mp_HoldCommand;     // The next one waits until it is released
		TCOptional<TCPromiseFuturePair<void>> mp_HeldReached;
		TCOptional<TCPromiseFuturePair<void>> mp_HeldReleased;
		bool mp_bRunning = false;
		bool mp_bStatusFails = false;
		bool mp_bStartFails = false;
	};

	auto CFakeColimaLauncher::f_LaunchEndedAtShutdown(CLaunch _Launch) -> TCFuture<CLaunchResult>
	{
		co_return co_await fp_Run(fg_Move(_Launch));
	}

	auto CFakeColimaLauncher::f_LaunchShortCommand(CLaunch _Launch, fp64 _Timeout) -> TCFuture<CLaunchResult>
	{
		co_return co_await fp_Run(fg_Move(_Launch));
	}

	auto CFakeColimaLauncher::fp_Run(CLaunch _Launch) -> TCFuture<CLaunchResult>
	{
		CLaunchResult Result;
		Result.m_ExitCode = 0;

		CStr Command = _Launch.m_Params.m_Target;
		CStr Parameters = _Launch.m_Params.m_Parameters;
		if (Command == "colima")
			Command = fg_GetStrSep(Parameters, " ");

		mp_Commands.f_Insert(Command);

		if (mp_HeldReached && Command == mp_HoldCommand)
		{
			mp_HeldReached->m_Promise.f_SetResult();
			co_await fg_Move(mp_HeldReleased->m_Future);
			mp_HeldReached.f_Clear();
			mp_HeldReleased.f_Clear();
		}

		if (Command == "status")
		{
			if (mp_bStatusFails)
				co_return DMibErrorInstance("The status command failed");

			Result.m_ExitCode = mp_bRunning ? 0 : 1;
		}
		else if (Command == "stop")
			mp_bRunning = false;
		else if (Command == "ssh")
			Result.m_ExitCode = 1;
		else if (Command == "start")
		{
			if (mp_bStartFails)
				co_return DMibErrorInstance("The start command failed");

			mp_StartParameters = Parameters;
			mp_bRunning = true;
		}

		co_return fg_Move(Result);
	}

	TCFuture<TCVector<CStr>> CFakeColimaLauncher::f_TakeCommands()
	{
		co_return fg_Move(mp_Commands);
	}

	TCFuture<CStr> CFakeColimaLauncher::f_GetStartParameters()
	{
		co_return mp_StartParameters;
	}

	TCFuture<void> CFakeColimaLauncher::f_SetStatusFails(bool _bFails)
	{
		mp_bStatusFails = _bFails;

		co_return {};
	}

	TCFuture<void> CFakeColimaLauncher::f_SetStartFails()
	{
		mp_bStartFails = true;

		co_return {};
	}

	TCFuture<void> CFakeColimaLauncher::f_HoldNext(CStr _Command)
	{
		mp_HoldCommand = _Command;
		mp_HeldReached = TCPromiseFuturePair<void>();
		mp_HeldReleased = TCPromiseFuturePair<void>();

		co_return {};
	}

	TCFuture<void> CFakeColimaLauncher::f_WaitForHeld()
	{
		co_await fg_Move(mp_HeldReached->m_Future);

		co_return {};
	}

	TCFuture<void> CFakeColimaLauncher::f_ReleaseHeld()
	{
		mp_HeldReleased->m_Promise.f_SetResult();

		co_return {};
	}

	struct CColimaTestState
	{
		CColimaTestState(CStr const &_Name);

		TCFuture<CActorSubscription> f_Use(CColimaConfig const &_Config, CStr const &_EnvironmentName = "Test");
		TCFuture<void> f_WaitUntilUsesWait();

		CStr m_RootDirectory;
		TCSharedPointer<CColimaConfig> m_pConfig = fg_Construct(); // The current configuration, which a start asks for
		TCActor<CFakeColimaLauncher> m_Launcher;
		TCActor<CColimaSystemActor> m_Colima;
	};

	CColimaTestState::CColimaTestState(CStr const &_Name)
		: m_RootDirectory(CFile::fs_GetProgramDirectory() / "AppManagerColimaSystemTests" / _Name)
		, m_Launcher(fg_ConstructActor<CFakeColimaLauncher>())
	{
		fg_TestAddCleanupPath(m_RootDirectory);
		if (CFile::fs_FileExists(m_RootDirectory))
			CFile::fs_DeleteDirectoryRecursive(m_RootDirectory);

		CFile::fs_CreateDirectory(m_RootDirectory);

		CColimaSystemOptions Options;
		Options.m_AppRoot = m_RootDirectory;
		Options.m_Executable = "colima";
		Options.m_Launcher = m_Launcher;
		Options.m_fGetConfig = g_ActorFunctorWeak / [pConfig = m_pConfig]() -> TCFuture<CColimaConfig>
			{
				co_return fg_TempCopy(*pConfig);
			}
		;
		Options.m_fStopEnvironments = g_ActorFunctorWeak / [](bool _bRunning) -> TCFuture<CActorSubscription>
			{
				co_return {};
			}
		;
		m_Colima = fg_ConstructActor<CColimaSystemActor>(fg_Move(Options));
	}

	TCFuture<CActorSubscription> CColimaTestState::f_Use(CColimaConfig const &_Config, CStr const &_EnvironmentName)
	{
		*m_pConfig = _Config;

		TCPromiseFuturePair<CActorSubscription> Use;
		m_Colima(&CColimaSystemActor::f_Use, _Config, _EnvironmentName, false) > fg_Move(Use.m_Promise);

		return fg_Move(Use.m_Future);
	}

	// An actor turn queued afterwards can observe whether the earlier use finished or entered its wait.
	TCFuture<void> CColimaTestState::f_WaitUntilUsesWait()
	{
		TCPromiseFuturePair<void> Handled;
		m_Colima(&CColimaSystemActor::f_ContainersStopped) > Handled.m_Promise / [Promise = Handled.m_Promise](bool _bStopped)
			{
				Promise.f_SetResult();
			}
		;

		return fg_Move(Handled.m_Future);
	}

	CColimaConfig fg_ColimaTestConfig(uint32 _CPUCount)
	{
		CColimaConfig Config;
		Config.m_Sizing.m_CPUCount = _CPUCount;

		return Config;
	}
}

struct CAppManager_ColimaSystem_Tests : public NMib::NTest::CTest
{
	void f_DoTests();
};

void CAppManager_ColimaSystem_Tests::f_DoTests()
{
	DMibTestSuite("Path With Local Tools")
	{
		DMibExpect(CProcessLauncherActor::fs_PathWithLocalTools("/usr/bin:/bin"), ==, "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin");
		DMibExpect(CProcessLauncherActor::fs_PathWithLocalTools("/usr/local/bin:/usr/bin"), ==, "/opt/homebrew/bin:/usr/local/bin:/usr/bin");
		DMibExpect(CProcessLauncherActor::fs_PathWithLocalTools("/opt/homebrew/bin:/usr/local/bin"), ==, "/opt/homebrew/bin:/usr/local/bin");
	};

	DMibTestSuite("Writable Mounts")
	{
		CColimaConfig Config;
		Config.m_Mounts["/App/Agent"] = false;
		Config.f_AddWritableMount("/Data/Reports");
		Config.f_AddWritableMount("/Data/Reports/");
		Config.f_AddWritableMount("/DataOther");

		TCMap<CStr, bool> Separate = {{"/App/Agent", false}, {"/Data/Reports", true}, {"/DataOther", true}};
		DMibExpect(Config.m_Mounts, ==, Separate);

		Config.f_AddWritableMount("/Data/");
		Config.f_AddWritableMount("/Data/Other");

		TCMap<CStr, bool> Combined = {{"/App/Agent", false}, {"/Data", true}, {"/DataOther", true}};
		DMibExpect(Config.m_Mounts, ==, Combined);
	};

	DMibTestSuite("Uses") -> TCFuture<void>
	{
		{
			DMibTestPath("Uses Share a Start");

			CColimaTestState State("SharedStart");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "start");
			auto First = State.f_Use(fg_ColimaTestConfig(2));
			auto Second = State.f_Use(fg_ColimaTestConfig(2));
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the start");
			co_await State.f_WaitUntilUsesWait();
			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);

			auto FirstUse = co_await fg_Move(First).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the first use");
			auto SecondUse = co_await fg_Move(Second).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the second use");
			auto StartCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(StartCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));

			auto Changed = State.f_Use(fg_ColimaTestConfig(4));
			co_await State.f_WaitUntilUsesWait();
			auto CommandsWhileUsed = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpectTrue(CommandsWhileUsed.f_IsEmpty());

			co_await fg_Exchange(FirstUse, nullptr)->f_Destroy();
			co_await State.f_WaitUntilUsesWait();
			auto CommandsWhileUsedOnce = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpectTrue(CommandsWhileUsedOnce.f_IsEmpty());

			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "start");
			co_await fg_Exchange(SecondUse, nullptr)->f_Destroy();
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the restart");

			auto Waiting = State.f_Use(fg_ColimaTestConfig(4));
			co_await State.f_WaitUntilUsesWait();
			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);

			auto ChangedUse = co_await fg_Move(Changed).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use with changed settings");
			auto WaitingUse = co_await fg_Move(Waiting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use that waited for the restart");
			auto RestartCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(RestartCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));
		}

		{
			DMibTestPath("Failed Start Tells Each Use Why");

			CColimaTestState State("FailedStart");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			co_await State.m_Launcher(&CFakeColimaLauncher::f_SetStartFails);
			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "start");
			auto First = State.f_Use(fg_ColimaTestConfig(2));
			auto Second = State.f_Use(fg_ColimaTestConfig(2));
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the start");
			co_await State.f_WaitUntilUsesWait();
			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);

			auto FirstResult = co_await fg_Move(First).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the first use").f_Wrap();
			auto SecondResult = co_await fg_Move(Second).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the second use").f_Wrap();
			DMibAssertFalse(!!FirstResult);
			DMibAssertFalse(!!SecondResult);
			DMibExpectTrue(FirstResult.f_GetExceptionStr().f_Find("The start command failed") >= 0);
			DMibExpect(SecondResult.f_GetExceptionStr(), ==, FirstResult.f_GetExceptionStr());
		}

		{
			DMibTestPath("Use That Keeps Shares");

			CColimaTestState State("KeepShares");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			auto Use = co_await State.f_Use(fg_ColimaTestConfig(2)).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use");
			co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);

			CColimaConfig RemovingConfig = fg_ColimaTestConfig(4);
			RemovingConfig.m_RemovingEnvironments["Removed"];

			// Hold a use to delay restart while verifying that a removal can still acquire the running VM.
			auto Changed = State.f_Use(fg_ColimaTestConfig(4));
			auto KeepUse = co_await State.f_Use(RemovingConfig, "Removed").f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use that keeps shares");

			co_await fg_Exchange(Use, nullptr)->f_Destroy();
			co_await State.f_WaitUntilUsesWait();
			auto CommandsWhileKept = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpectTrue(CommandsWhileKept.f_IsEmpty());

			// Update fixture configuration without acquiring a runtime use to simulate settings changing during the wait.
			*State.m_pConfig = fg_ColimaTestConfig(6);

			co_await fg_Exchange(KeepUse, nullptr)->f_Destroy();
			auto ChangedUse = co_await fg_Move(Changed).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use with changed settings");
			auto ChangedCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(ChangedCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));
			DMibExpectTrue((co_await State.m_Launcher(&CFakeColimaLauncher::f_GetStartParameters)).f_Find("--cpu 6 ") >= 0);
		}

		{
			DMibTestPath("Removal While a Use Waits");

			CColimaTestState State("RemovalWhileWaiting");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			auto Use = co_await State.f_Use(fg_ColimaTestConfig(2)).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use");
			co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);

			auto Waiting = State.f_Use(fg_ColimaTestConfig(4), "Removed");
			co_await State.f_WaitUntilUsesWait();

			CColimaConfig RemovingConfig = fg_ColimaTestConfig(6);
			RemovingConfig.m_RemovingEnvironments["Removed"];
			*State.m_pConfig = RemovingConfig;

			co_await fg_Exchange(Use, nullptr)->f_Destroy();
			auto RemovedUse = co_await fg_Move(Waiting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use of the removed environment");
			auto WaitingCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpectTrue(WaitingCommands.f_IsEmpty());
			co_await fg_Exchange(RemovedUse, nullptr)->f_Destroy();

			co_await State.m_Colima(&CColimaSystemActor::f_CheckAtNextUse);
			auto CheckedUse = co_await State.f_Use(RemovingConfig, "Removed").f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use after the check");
			auto CheckedCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(CheckedCommands, ==, fg_CreateVector<CStr>("status", "docker", "docker"));
			co_await fg_Exchange(CheckedUse, nullptr)->f_Destroy();

			auto OtherUse = co_await State.f_Use(RemovingConfig).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use of another environment");
			auto OtherCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(OtherCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));
		}

		{
			DMibTestPath("Removal While a Start Runs");

			CColimaTestState State("RemovalDuringStart");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "start");
			auto Starting = State.f_Use(fg_ColimaTestConfig(2));
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the start");

			auto Waiting = State.f_Use(fg_ColimaTestConfig(2), "Removed");
			auto Changed = State.f_Use(fg_ColimaTestConfig(4));
			co_await State.f_WaitUntilUsesWait();

			CColimaConfig RemovingConfig = fg_ColimaTestConfig(4);
			RemovingConfig.m_RemovingEnvironments["Removed"];
			*State.m_pConfig = RemovingConfig;

			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);
			auto Use = co_await fg_Move(Starting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use that started the machine");
			auto RemovedUse = co_await fg_Move(Waiting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use of the removed environment");
			auto StartCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(StartCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));

			co_await fg_Exchange(RemovedUse, nullptr)->f_Destroy();
			co_await fg_Exchange(Use, nullptr)->f_Destroy();
			auto ChangedUse = co_await fg_Move(Changed).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use with changed settings");
			auto ChangedCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(ChangedCommands, ==, fg_CreateVector<CStr>("status", "stop", "start", "docker", "docker"));
			co_await fg_Exchange(ChangedUse, nullptr)->f_Destroy();

			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "status");
			auto Checking = State.f_Use(fg_ColimaTestConfig(6), "Removed");
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the status command");
			*State.m_pConfig = RemovingConfig;
			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);
			auto CheckedUse = co_await fg_Move(Checking).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use after the status command");
			auto CheckedCommands = co_await State.m_Launcher(&CFakeColimaLauncher::f_TakeCommands);
			DMibExpect(CheckedCommands, ==, fg_CreateVector<CStr>("status", "docker", "docker"));
		}

		{
			DMibTestPath("Shutdown Ends Waits");

			CColimaTestState State("Shutdown");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			co_await State.m_Launcher(&CFakeColimaLauncher::f_HoldNext, "start");
			auto Starting = State.f_Use(fg_ColimaTestConfig(2));
			auto Waiting = State.f_Use(fg_ColimaTestConfig(2));
			co_await State.m_Launcher(&CFakeColimaLauncher::f_WaitForHeld).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the start");
			co_await State.f_WaitUntilUsesWait();

			co_await State.m_Colima(&CColimaSystemActor::f_BeginShutdown);
			auto WaitingResult = co_await fg_Move(Waiting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the refused use").f_Wrap();
			DMibAssertFalse(!!WaitingResult);
			DMibExpect(WaitingResult.f_GetExceptionStr(), ==, "The AppManager is shutting down");

			co_await State.m_Launcher(&CFakeColimaLauncher::f_ReleaseHeld);
			auto StartingResult = co_await fg_Move(Starting).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the ended start").f_Wrap();
			DMibAssertFalse(!!StartingResult);
			DMibExpect(StartingResult.f_GetExceptionStr(), ==, "The AppManager is shutting down");
		}

		{
			DMibTestPath("Failed Unmount");

			CColimaTestState State("Unmount");
			auto DestroyColima = co_await fg_AsyncDestroy(State.m_Colima);

			CColimaDataVolume Volume{.m_Name = "Test", .m_ImagePath = State.m_RootDirectory / "Test.img", .m_MountPath = "/mnt/Test"};
			auto fUnmount = [&]() -> TCFuture<void>
				{
					TCPromiseFuturePair<void> Unmount;
					State.m_Colima(&CColimaSystemActor::f_UnmountDataVolume, Volume, "Test") > fg_Move(Unmount.m_Promise);

					return fg_Move(Unmount.m_Future);
				}
			;

			// The image stays when status confirms a running VM. The fixture also exercises the fallback when status is unavailable.
			DMibExpectTrue(co_await State.m_Colima(&CColimaSystemActor::f_IsStopped, "Test"));
			co_await fUnmount();

			auto Use = co_await State.f_Use(fg_ColimaTestConfig(2)).f_Timeout(gs_ColimaTimeout, "Timed out waiting for the use");
			DMibExpectFalse(co_await State.m_Colima(&CColimaSystemActor::f_IsStopped, "Test"));
			auto Result = co_await fUnmount().f_Wrap();
			DMibAssertFalse(Result);
			DMibExpectTrue(Result.f_GetExceptionStr().f_Find("Keeping data volume image") >= 0);

			co_await State.m_Launcher(&CFakeColimaLauncher::f_SetStatusFails, true);
			bool bStoppedAfterFailedStatus = co_await State.m_Colima(&CColimaSystemActor::f_IsStopped, "Test");
			DMibExpectFalse(bStoppedAfterFailedStatus);
			co_await fUnmount();
		}

		co_return {};
	};
}

DMibTestRegister(CAppManager_ColimaSystem_Tests, Malterlib::Cloud);
