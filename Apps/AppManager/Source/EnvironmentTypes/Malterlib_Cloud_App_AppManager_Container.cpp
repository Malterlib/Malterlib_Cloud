// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_Container.h"

namespace NMib::NCloud::NAppManager
{
	CContainerActor::CContainerActor(CContainerOptions &&_Options)
		: mp_Options(fg_Move(_Options))
	{
	}

	// Returns what identifies the container in commands, or an empty string. An inspection error counts as absence. If removal follows and the runtime has
	// recovered, it can replace the existing container and discard its writable layer.
	TCFuture<CStr> CContainerActor::f_Find()
	{
		auto Container = co_await fp_OwnContainer(mp_Options.m_ContainerName).f_Wrap();
		if (Container)
			co_return fg_Move(*Container);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", Container.f_GetExceptionStr());

		co_return {};
	}

	TCFuture<void> CContainerActor::f_PullImage()
	{
		if (mp_bPullCanceled)
			co_return DMibErrorInstance("The pull of image '{}' was canceled"_f << mp_Options.m_Image);

		TCVector<CStr> Arguments;
		if (mp_Options.m_Runtime.f_IsAppleContainer())
			Arguments.f_Insert(fg_CreateVector<CStr>("image", "pull", "--arch", "arm64")); // Without this it downloads and unpacks the image for every architecture
		else
			Arguments.f_Insert("pull");
		Arguments.f_Insert(mp_Options.m_Image);

		auto Result = co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchCancelable, fp_Command(fg_Move(Arguments), "ContainerPull"), mp_PullID).f_Wrap();
		if (mp_bPullCanceled)
			co_return DMibErrorInstance("The pull of image '{}' was canceled"_f << mp_Options.m_Image);

		if (!Result || Result->m_ExitCode != 0)
			co_return DMibErrorInstance("Failed to pull image '{}': {}"_f << mp_Options.m_Image << fsp_FailureText(Result));

		co_return {};
	}

	TCFuture<void> CContainerActor::f_CheckOwner()
	{
		co_await fp_OwnContainer(mp_Options.m_ContainerName);

		co_return {};
	}

	TCFuture<bool> CContainerActor::f_HasImage()
	{
		auto Result = co_await fp_RunShortCommand(fg_CreateVector<CStr>("image", "inspect", mp_Options.m_Image), "ImageInspect").f_Wrap();

		co_return Result && Result->m_ExitCode == 0;
	}

	TCFuture<void> CContainerActor::f_CancelPull()
	{
		mp_bPullCanceled = true;

		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_CancelLaunch, mp_PullID);
	}

	TCFuture<void> CContainerActor::f_Stop()
	{
		// Skip a stop command while the managed VM is known to have no running containers during restart.
		if (mp_Options.m_Runtime.m_bColimaSystem && co_await mp_Options.m_ColimaSystem(&CColimaSystemActor::f_ContainersStopped))
			co_return {};

		auto Container = co_await fp_Inspect(mp_Options.m_ContainerName).f_Wrap();
		if (!Container)
		{
			if (co_await fp_IsSystemStopped())
				co_return {};

			co_return Container.f_GetException();
		}

		if (Container->m_ID.f_IsEmpty() || !Container->m_bOwn)
			co_return {};

		// Let a normal stop wait for the runtime's grace period, which can exceed the short command timeout. Shutdown applies its own
		// graceful and force-stop deadlines.
		constexpr fp64 c_StopTimeout = 60.0 * 60.0;

		auto Arguments = fg_CreateVector<CStr>("stop");

		// Set the stop signal and grace period on the Apple container stop command. Docker records them at container creation.
		if (mp_Options.m_Runtime.f_IsAppleContainer())
			Arguments.f_Insert(fg_CreateVector<CStr>("--signal", "SIGTERM", "--time", "80"));

		Arguments.f_Insert(Container->m_ID);

		auto Result = co_await fp_RunShortCommand(fg_Move(Arguments), "ContainerStop", c_StopTimeout).f_Wrap();
		if (Result && Result->m_ExitCode == 0)
			co_return {};

		if (co_await fp_IsSystemStopped())
			co_return {};

		// For a failed inspect, also check the stop error against the runtime’s missing-container matcher. AppleContainer accepts generic
		// not-found text.
		if ((co_await f_Find()).f_IsEmpty() && Result && mp_Options.m_Runtime.f_ReportsMissingContainer(Result->f_GetErrorOut()))
			co_return {};

		co_return DMibErrorInstance("Failed to stop container '{}': {}"_f << mp_Options.m_ContainerName << fsp_FailureText(Result));
	}

	TCFuture<void> CContainerActor::f_Kill()
	{
		CStr Container = co_await fp_OwnContainer(mp_Options.m_ContainerName);
		if (Container.f_IsEmpty())
			co_return DMibErrorInstance("There is no container '{}' to kill"_f << mp_Options.m_ContainerName);

		auto Result = co_await fp_RunShortCommand(fg_CreateVector<CStr>("kill", Container), "ContainerKill").f_Wrap();
		if (!Result || Result->m_ExitCode != 0)
			co_return DMibErrorInstance("Failed to kill container '{}': {}"_f << mp_Options.m_ContainerName << fsp_FailureText(Result));

		co_return {};
	}

	TCFuture<void> CContainerActor::f_Remove()
	{
		co_return co_await f_RemoveOwn(mp_Options.m_ContainerName);
	}

	// Makes sure that a new container can get the name.
	TCFuture<void> CContainerActor::f_RemoveOwn(CStr _ContainerName)
	{
		co_await fp_OwnContainer(_ContainerName);

		co_return co_await f_RemoveNamed(_ContainerName);
	}

	// Leaves a container that someone else created with this name. Removing a large writable layer can take longer than a short command. A
	// cleanup container that survives shutdown can keep deleting application data from the mounted storage.
	TCFuture<void> CContainerActor::f_RemoveNamed(CStr _ContainerName)
	{
		CFoundContainer Container = co_await fp_Inspect(_ContainerName);
		if (Container.m_ID.f_IsEmpty() || !Container.m_bOwn)
			co_return {};

		auto Arguments = fg_CreateVector<CStr>("rm", "--force");
		if (!mp_Options.m_Runtime.f_IsAppleContainer())
			Arguments.f_Insert("--volumes"); // Only the anonymous volumes that the image declares. Named volumes remain.
		Arguments.f_Insert(Container.m_ID);

		auto Result = co_await fp_RunCommandEndedAtShutdown(fg_Move(Arguments), "ContainerRemove").f_Wrap();
		if (Result && (Result->m_ExitCode == 0 || mp_Options.m_Runtime.f_ReportsMissingContainer(Result->f_GetErrorOut())))
			co_return {};

		co_return DMibErrorInstance("Failed to remove container '{}': {}"_f << _ContainerName << fsp_FailureText(Result));
	}

	namespace
	{
		// The place of the labels differs between versions of the Apple runtime
		CStr fg_FindContainerOwner(CJsonSorted const &_Json)
		{
			if (_Json.f_IsObject())
			{
				if (auto *pOwner = _Json.f_GetMember(gc_pContainerOwnerLabel, EJsonType_String))
					return pOwner->f_String();

				for (auto &Member : _Json.f_Object())
				{
					if (CStr Owner = fg_FindContainerOwner(Member.f_Value()); !Owner.f_IsEmpty())
						return Owner;
				}
			}
			else if (_Json.f_IsArray())
			{
				for (auto &Element : _Json.f_Array())
				{
					if (CStr Owner = fg_FindContainerOwner(Element); !Owner.f_IsEmpty())
						return Owner;
				}
			}

			return {};
		}
	}

	auto CContainerActor::fp_Inspect(CStr _ContainerName) -> TCFuture<CFoundContainer>
	{
		bool bAppleContainer = mp_Options.m_Runtime.f_IsAppleContainer();

		TCVector<CStr> Arguments;
		if (bAppleContainer)
			Arguments = fg_CreateVector<CStr>("inspect", _ContainerName);
		else
		{
			CStr Format = CStr("{{.Id}} {{index .Config.Labels \"") + gc_pContainerOwnerLabel + "\"}}";
			Arguments = fg_CreateVector<CStr>("container", "inspect", "--format", Format, _ContainerName);
		}

		auto Result = co_await fp_RunShortCommand(fg_Move(Arguments), "ContainerInspect").f_Wrap();
		if (Result && Result->m_ExitCode != 0 && mp_Options.m_Runtime.f_ReportsMissingContainer(Result->f_GetErrorOut()))
			co_return {};

		if (!Result || Result->m_ExitCode != 0)
			co_return DMibErrorInstance("Failed to inspect container '{}': {}"_f << _ContainerName << fsp_FailureText(Result));

		CStr Output = Result->f_GetStdOut().f_Trim();
		CFoundContainer Found;
		if (!bAppleContainer)
		{
			aint iOwner = Output.f_FindChar(' ');
			Found.m_ID = iOwner < 0 ? Output : Output.f_Left(iOwner);
			Found.m_bOwn = iOwner >= 0 && Output.f_Extract(iOwner + 1) == mp_Options.m_Owner;

			co_return fg_Move(Found);
		}

		auto CaptureScope = co_await (g_CaptureExceptions % CStr("Failed to read the inspection of container '{}'"_f << _ContainerName));
		CJsonSorted Json = CJsonSorted::fs_FromString(Output);
		if (Json.f_IsArray() && Json.f_Array().f_IsEmpty())
			co_return {};

		Found.m_ID = _ContainerName;
		Found.m_bOwn = fg_FindContainerOwner(Json) == mp_Options.m_Owner;

		co_return fg_Move(Found);
	}

	// Someone else can have created a container with the same name. Returns the ID of the container if it belongs to this AppManager, so that a command cannot
	// reach one that took its name meanwhile, and an empty string if there is none.
	TCFuture<CStr> CContainerActor::fp_OwnContainer(CStr _ContainerName)
	{
		CFoundContainer Found = co_await fp_Inspect(_ContainerName);
		if (!Found.m_ID.f_IsEmpty() && !Found.m_bOwn)
			co_return DMibErrorInstance("Container '{}' was not created by this AppManager. Remove or rename it."_f << _ContainerName);

		co_return fg_Move(Found.m_ID);
	}

	TCFuture<CStr> CContainerActor::f_GetOwnID()
	{
		CStr ID = co_await fp_OwnContainer(mp_Options.m_ContainerName);
		if (ID.f_IsEmpty())
			co_return DMibErrorInstance("Container '{}' does not exist. It is created when the environment starts."_f << mp_Options.m_ContainerName);

		co_return fg_Move(ID);
	}

	CStr CContainerActor::fsp_FailureText(TCAsyncResult<CLaunchResult> const &_Result)
	{
		if (!_Result)
			return _Result.f_GetExceptionStr();

		return "status {}: {}"_f << _Result->m_ExitCode << CStr(_Result->f_GetErrorOut().f_Trim());
	}

	TCFuture<bool> CContainerActor::fp_IsSystemStopped()
	{
		CStr LogName = "Environment/{}/ContainerSystemStatus"_f << mp_Options.m_EnvironmentName;

		if (mp_Options.m_Runtime.m_bColimaSystem)
			co_return co_await mp_Options.m_ColimaSystem(&CColimaSystemActor::f_IsStopped, LogName);

#ifdef DPlatformFamily_macOS
		if (mp_Options.m_Runtime.m_bAppleContainerSystem)
			co_return co_await mp_Options.m_AppleContainerSystem(&CAppleContainerSystemActor::f_IsStopped, LogName);
#endif

		co_return false;
	}

	auto CContainerActor::fp_RunShortCommand(TCVector<CStr> _Arguments, CStr _LogName, fp64 _Timeout) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchShortCommand, fp_Command(fg_Move(_Arguments), _LogName), _Timeout);
	}

	auto CContainerActor::fp_RunCommandEndedAtShutdown(TCVector<CStr> _Arguments, CStr _LogName) -> TCFuture<CLaunchResult>
	{
		co_return co_await mp_Options.m_Launcher(&CProcessLauncherActor::f_LaunchEndedAtShutdown, fp_Command(fg_Move(_Arguments), _LogName));
	}

	CProcessLaunchActor::CSimpleLaunch CContainerActor::fp_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		return mp_Options.m_Runtime.f_Command(fg_Move(_Arguments), "Environment/{}/{}"_f << mp_Options.m_EnvironmentName << _LogName);
	}
}
