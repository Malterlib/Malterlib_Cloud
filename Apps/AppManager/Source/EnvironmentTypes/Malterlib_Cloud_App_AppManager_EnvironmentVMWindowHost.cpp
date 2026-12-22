// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

#ifdef DPlatformFamily_macOS

#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"
#include "Malterlib_Cloud_App_AppManager_EnvironmentVMWindowHost.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<CEJsonSorted> fg_HandleEnvironmentWindowRequest(CEJsonSorted _Params, CEJsonSorted _Request, NStorage::TCSharedPointer<CRunLoop> _pRunLoop)
	{
		using namespace NVirtualization;

		struct CWindowRun
		{
			CVirtualMachineConfig m_Config;
			EVirtualizationBackend m_Backend = EVirtualizationBackend_Default;
			CStr m_Title;
			TCPromise<CEJsonSorted> m_Promise;
		};

		TCPromiseFuturePair<CEJsonSorted> Done;

		NStorage::TCSharedPointer<CWindowRun> pRun = fg_Construct();
		pRun->m_Promise = Done.m_Promise;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Invalid VM window configuration");
			pRun->m_Config = fg_ParseVMWindowConfig(_Request, pRun->m_Backend, pRun->m_Title);
		}

		// Run the guest window on the command-line process's main thread, which pumps its run loop while AppManager handles the command.
		_pRunLoop->f_Dispatcher()
			(
				[pRun](CConcurrencyThreadLocal &_ThreadLocal)
				{
					bool bStarted = false;
					CStr Error = fg_RunVirtualMachineWindow
						(
							pRun->m_Backend
							, fg_Move(pRun->m_Config)
							, pRun->m_Title
							, EVirtualMachineWindowFlag_None
							, [&bStarted](CStr const &_GuestAddress)
							{
								bStarted = true;
							}
						)
					;

					CEJsonSorted Reply;
					Reply["Started"] = bStarted;
					Reply["Error"] = Error;
					pRun->m_Promise.f_SetResult(fg_Move(Reply));
				}
			)
		;

		co_return co_await fg_Move(Done.m_Future);
	}

	namespace
	{
		constexpr ch8 const gc_VMWindowRunningMarker[] = "MalterlibVMWindowRunning";
	}

	uint32 fg_RunVMWindowHost(CStr const &_ConfigPath)
	{
		using namespace NVirtualization;

		CStr Error;
		try
		{
			CStr ConfigContents = CFile::fs_ReadStringFromFile(_ConfigPath, true);

			// Delete the configuration after reading it because it can contain credentials. Each start writes another copy.
			try
			{
				CFile::fs_DeleteFile(_ConfigPath);
			}
			catch (CException const &_Exception)
			{
				DMibConErrOut("Failed to delete the window host configuration: {}\n", _Exception);
			}

			CEJsonSorted Json = CEJsonSorted::fs_FromString(ConfigContents, _ConfigPath);

			EVirtualizationBackend Backend;
			CStr Title;
			CVirtualMachineConfig Config = fg_ParseVMWindowConfig(Json, Backend, Title);

			Error = fg_RunVirtualMachineWindow
				(
					Backend
					, fg_Move(Config)
					, Title
					, EVirtualMachineWindowFlag_Host
					, [](CStr const &_GuestAddress)
					{
						DMibConOut("{} {}\n", gc_VMWindowRunningMarker, _GuestAddress);
					}
				)
			;
		}
		catch (CException const &_Exception)
		{
			Error = "Failed to run the virtual machine window host: {}"_f << _Exception;
		}

		if (!Error.f_IsEmpty())
		{
			DMibConErrOut("{}\n", Error);
			return 1;
		}

		return 0;
	}

	namespace
	{
		struct CVMWindowHostRunningMarkerActor : public NProcess::CProcessLaunchActor
		{
			CVMWindowHostRunningMarkerActor(TCPromise<CStr> const &_RunningPromise);

		protected:
			bool fp_WillFilterOutput() override;
			void fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output) override;

		private:
			TCPromise<CStr> mp_RunningPromise; /// Resolves to the guest address when the host reports startup.
			bool mp_bRunning = false;
		};

		CVMWindowHostRunningMarkerActor::CVMWindowHostRunningMarkerActor(TCPromise<CStr> const &_RunningPromise)
			: mp_RunningPromise(_RunningPromise)
		{
		}

		bool CVMWindowHostRunningMarkerActor::fp_WillFilterOutput()
		{
			return true;
		}

		void CVMWindowHostRunningMarkerActor::fp_FilterOutput(NProcess::EProcessLaunchOutputType _OutputType, CStr &o_Output)
		{
			if (_OutputType != NProcess::EProcessLaunchOutputType_StdOut)
				return;

			aint iMarker = o_Output.f_Find(gc_VMWindowRunningMarker);
			if (mp_bRunning || iMarker < 0)
				return;

			mp_bRunning = true;

			CStr GuestAddress = o_Output.f_Extract(iMarker + aint(sizeof(gc_VMWindowRunningMarker) - 1));
			if (aint iLineEnd = GuestAddress.f_FindChar('\n'); iLineEnd >= 0)
				GuestAddress = GuestAddress.f_Left(iLineEnd);

			mp_RunningPromise.f_SetResult(CStr(GuestAddress.f_Trim()));
		}
	}

	CVMWindowHostActor::CVMWindowHostActor(CStr &&_ConfigPath, CStr &&_WorkingDirectory, CStr &&_LogName)
		: mp_ConfigPath(fg_Move(_ConfigPath))
		, mp_WorkingDirectory(fg_Move(_WorkingDirectory))
		, mp_LogName(fg_Move(_LogName))
	{
	}

	TCFuture<void> CVMWindowHostActor::f_Start()
	{
		using namespace NVirtualization;

		if (mp_State == EVirtualMachineState_Running || mp_State == EVirtualMachineState_Starting)
			co_return {};

		mp_State = EVirtualMachineState_Starting;
		mp_bHostLaunchFinished = false;
		umint nForceStops = mp_nForceStops;

		// Stop a stale window host before launching another, since the old process can retain the VM's auxiliary storage lock.
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [ConfigPath = mp_ConfigPath]()
					{
						CStr ProgramPath = CFile::fs_GetProgramPath();

						CProcessLaunch::fs_KillProcesses
							(
								[&](NProcess::CProcessInfo const &_ProcessInfo) -> bool
								{
									if (_ProcessInfo.m_FullPath != ProgramPath)
										return false;

									for (auto const &Arg : _ProcessInfo.m_Args)
									{
										if (Arg == ConfigPath)
											return true;
									}

									return false;
								}
								, NProcess::EProcessInfoFlag_FullPath | NProcess::EProcessInfoFlag_Args
							)
						;
					}
				)
				.f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop a stale virtual machine window host")
			;
		}

		// Check for a force-stop after the wait. It can arrive before there is a window process to terminate.
		if (mp_nForceStops != nForceStops)
		{
			mp_State = EVirtualMachineState_Stopped;
			co_return DMibErrorInstance("The virtual machine was force-stopped while it started");
		}

		TCPromiseFuturePair<CStr> RunningPromise;
		TCPromiseFuturePair<void> ExitPromise;

		mp_Launch = fg_ConstructActor<CVMWindowHostRunningMarkerActor>(RunningPromise.m_Promise);
		mp_ExitFuture = fg_Move(ExitPromise.m_Future);

		auto Promise = RunningPromise.m_Promise;
		auto HostExitPromise = ExitPromise.m_Promise;
		CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
			(
				CFile::fs_GetProgramPath()
				, fg_CreateVector<CStr>("--vm-window-run", "--config", mp_ConfigPath)
				, mp_WorkingDirectory
				, [this, Promise, HostExitPromise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
				{
					switch (_State.f_GetTypeID())
					{
					case NProcess::EProcessLaunchState_Launched: break;
					case NProcess::EProcessLaunchState_LaunchFailed:
						{
							auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
							mp_bHostLaunchFinished = true;
							if (!Promise.f_IsSet())
								Promise.f_SetException(DMibErrorInstance("Failed to launch the window host: {}"_f << LaunchError).f_ExceptionPointer());
							if (!HostExitPromise.f_IsSet())
								HostExitPromise.f_SetResult();
						}
						break;
					case NProcess::EProcessLaunchState_Exited:
						{
							auto ExitStatus = _State.f_Get<NProcess::EProcessLaunchState_Exited>();
							mp_bHostLaunchFinished = true;
							if (!Promise.f_IsSet())
							{
								Promise.f_SetException
									(
										DMibErrorInstance
										(
											"The window host exited with '{}' before the machine started. Its error is in the AppManager log under '{}'"_f << ExitStatus << mp_LogName
										)
										.f_ExceptionPointer()
									)
								;
							}
							if (!HostExitPromise.f_IsSet())
								HostExitPromise.f_SetResult();
						}
						break;
					}
				}
			)
		;
		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
		Launch.m_LogName = mp_LogName;

		auto LaunchSubscription = co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_Launch, Launch, fg_ThisActor(this)).f_Wrap();
		if (!LaunchSubscription)
		{
			mp_State = EVirtualMachineState_Failed;
			co_return LaunchSubscription.f_GetException();
		}

		mp_LaunchSubscription = fg_Move(*LaunchSubscription);

		auto Result = co_await fg_Move(RunningPromise.m_Future).f_Timeout(120.0, "Timed out waiting for the virtual machine window host to start the machine").f_Wrap();

		if (!Result)
		{
			mp_State = EVirtualMachineState_Failed;
			co_return Result.f_GetException();
		}

		mp_GuestAddress = fg_Move(*Result);
		mp_State = EVirtualMachineState_Running;

		co_return {};
	}

	TCFuture<void> CVMWindowHostActor::f_Stop()
	{
		using namespace NVirtualization;

		if (!mp_Launch)
		{
			mp_State = EVirtualMachineState_Stopped;
			co_return {};
		}

		mp_State = EVirtualMachineState_Stopping;

		if (!mp_bHostLaunchFinished)
		{
			// Let the window host stop its guest before destroying the launcher. It keeps running when the guest refuses to stop.
			auto StopResult = co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_StopProcess).f_Timeout(60.0, "Timed out waiting for the virtual machine window host to exit").f_Wrap();
			if (!StopResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to stop the virtual machine window host: {}", StopResult.f_GetExceptionStr());

				co_return co_await f_ForceStop();
			}
		}

		co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the virtual machine window host launch");

		mp_LaunchSubscription.f_Clear();
		mp_State = EVirtualMachineState_Stopped;

		co_return {};
	}

	TCFuture<bool> CVMWindowHostActor::f_WaitForStop(fp64 _TimeoutSeconds)
	{
		using namespace NVirtualization;

		if (!mp_Launch || !mp_ExitFuture.f_IsValid())
			co_return true;

		auto Result = co_await fg_Move(mp_ExitFuture).f_Timeout(_TimeoutSeconds, "Timed out waiting for the virtual machine to stop").f_Wrap();

		co_return (bool)Result;
	}

	TCFuture<void> CVMWindowHostActor::f_ForceStop()
	{
		using namespace NVirtualization;

		++mp_nForceStops;

		if (!mp_Launch)
		{
			mp_State = EVirtualMachineState_Stopped;
			co_return {};
		}

		mp_State = EVirtualMachineState_Stopping;

		if (!mp_bHostLaunchFinished)
		{
			// Terminate the window host and its VM together. If launch has not reported its process yet, queue the termination for when it
			// does.
			co_await fg_TempCopy(mp_Launch)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill the virtual machine window host")
			;
		}

		co_await fg_Move(mp_Launch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the virtual machine window host launch");

		mp_LaunchSubscription.f_Clear();
		mp_State = EVirtualMachineState_Stopped;

		co_return {};
	}

	TCFuture<NVirtualization::EVirtualMachineState> CVMWindowHostActor::f_GetState()
	{
		co_return mp_State;
	}

	TCFuture<NVirtualization::EVirtualMachineCapability> CVMWindowHostActor::f_GetCapabilities()
	{
		using namespace NVirtualization;

		co_return EVirtualMachineCapability_SharedFolders | EVirtualMachineCapability_MacOSGuests;
	}

	TCFuture<CStr> CVMWindowHostActor::f_GetGuestAddress()
	{
		co_return mp_GuestAddress;
	}

	TCFuture<void> CVMWindowHostActor::fp_Destroy()
	{
		if (mp_Launch)
			co_await f_Stop().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the virtual machine window host at destroy");

		co_return co_await CActor::fp_Destroy();
	}
}

#endif
