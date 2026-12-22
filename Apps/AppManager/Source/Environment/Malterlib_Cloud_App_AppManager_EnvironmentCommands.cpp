// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/CommandLine/TableRenderer>

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_AddEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();

		CEnvironmentSettings Settings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;

		{
			CStr Error;
			if (!Settings.f_ParseSettings(_Params, ChangedSettings, Error))
				co_return DMibErrorInstance(Error);
		}

		auto Result = co_await mp_pEnvironmentManager->f_AddEnvironment
			(
				Name
				, Settings
				, ChangedSettings
				, [=](CStr const &_Info)
				{
					*_pCommandLine += _Info + DMibNewLine;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
			.f_Wrap()
		;

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_ChangeEnvironmentSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();

		CEnvironmentSettings Settings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;

		{
			CStr Error;
			if (!Settings.f_ParseSettings(_Params, ChangedSettings, Error))
				co_return DMibErrorInstance(Error);
		}

		auto Result = co_await mp_pEnvironmentManager->f_ChangeEnvironmentSettings
			(
				Name
				, Settings
				, ChangedSettings
				, [=](CStr const &_Info)
				{
					*_pCommandLine += _Info + DMibNewLine;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
			.f_Wrap()
		;

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RemoveEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();

		auto Result = co_await mp_pEnvironmentManager->f_RemoveEnvironment
			(
				Name
				, _Params["DeleteApplicationData"].f_Boolean()
				, [=](CStr const &_Info)
				{
					*_pCommandLine += _Info + DMibNewLine;
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
			.f_Wrap()
		;

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StartEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await mp_pEnvironmentManager->f_StartEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StopEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await mp_pEnvironmentManager->f_StopEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RestartEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await mp_pEnvironmentManager->f_RestartEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_PullEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await mp_pEnvironmentManager->f_PullEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnvironmentBash(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();
		CStr Shell = _Params["Shell"].f_String();

		co_await mp_pEnvironmentManager->f_CheckEnvironmentAccess(Name, fg_GetCallingHostInfo());

		auto *pFindEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(Name);
		if (!pFindEnvironment)
		{
			co_await _pCommandLine->f_StdErr("No such environment '{}'\n"_f << Name);
			co_return 1;
		}

		auto pEnvironment = *pFindEnvironment;

		if (!pEnvironment->m_Settings.f_Traits().m_bHasShell)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' is not a container environment\n"_f << Name);
			co_return 1;
		}

		// Name the container by its ID, since another one can take its name
		auto Container = co_await mp_pEnvironmentManager->f_GetContainerID(pEnvironment).f_Wrap();
		if (!Container)
		{
			co_await _pCommandLine->f_StdErr("{}\n"_f << Container.f_GetExceptionStr());
			co_return 1;
		}

		TCVector<CStr> Parts;
		Parts.f_Insert(mp_pEnvironmentManager->f_GetContainerRuntime().m_Executable);
		Parts.f_Insert("exec");
		Parts.f_Insert("--interactive");
		Parts.f_Insert("--tty");
		Parts.f_Insert(fg_Move(*Container));
		Parts.f_Insert(fg_Move(Shell));

		// The output joins arguments with spaces. The caller must quote any argument that needs shell quoting.
		CStr Command;
		for (auto &Part : Parts)
		{
			if (!Command.f_IsEmpty())
				Command += " ";

			Command += Part;
		}

		co_await _pCommandLine->f_StdOut("{}\n"_f << Command);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnumEnvironments(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		bool bVerbose = _Params["Verbose"].f_Boolean();
		CStr Name = _Params["Name"].f_String();

		auto AnsiEncoding = _pCommandLine->f_AnsiEncoding();
		CTableRenderHelper TableRenderer = _pCommandLine->f_TableRenderer();
		TableRenderer.f_AddHeadings("Environment", "Type", "Status", "Applications", "Settings");

		TCMap<CStr, CAppManagerInterface::CEnvironmentInfo> EnvironmentInfo = co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_GetEnvironments);
		for (auto &Environment : EnvironmentInfo)
		{
			auto &EnvironmentName = EnvironmentInfo.fs_GetKey(Environment);
			if (!Name.f_IsEmpty() && EnvironmentName != Name)
				continue;

			auto fAddProperty = [&](CStr &o_String, CStr const &_Property, auto const &_Value)
				{
					o_String += "{}{}:{} "_f << AnsiEncoding.f_Prompt() << _Property << AnsiEncoding.f_Default();
					o_String += CStr::fs_ToStr(_Value);
					o_String += "\n";
				}
			;

			CStr Settings;
			fAddProperty(Settings, "Agent application", Environment.m_AgentApplication);
			if (!Environment.m_ParentApplication.f_IsEmpty())
				fAddProperty(Settings, "Parent application", Environment.m_ParentApplication);
			fAddProperty(Settings, "Auto start", Environment.m_bAutoStart);

			if (Environment.m_Type == CAppManagerInterface::EEnvironmentType_Container)
			{
				fAddProperty(Settings, "Image", Environment.m_ContainerImage);
				fAddProperty(Settings, "Network", Environment.m_ContainerNetwork);
				if (Environment.m_bContainerReadOnly)
					fAddProperty(Settings, "Read only", Environment.m_bContainerReadOnly);
				if (bVerbose)
				{
					fAddProperty(Settings, "Extra mounts", "{}"_f << Environment.m_ContainerExtraMounts);
					fAddProperty(Settings, "Extra arguments", "{vs}"_f << Environment.m_ContainerExtraArguments);
				}
			}
			else if (Environment.m_Type == CAppManagerInterface::EEnvironmentType_VM)
			{
				fAddProperty(Settings, "Image", Environment.m_VMImage);
				fAddProperty(Settings, "Backend", Environment.m_VMBackend);
				fAddProperty(Settings, "CPU count", Environment.m_VMCPUCount);
				fAddProperty(Settings, "Memory MiB", Environment.m_VMMemoryMB);
				fAddProperty(Settings, "Initial data disk GiB", Environment.m_VMDataDiskGB);
			}

			if (Environment.m_MemoryLimitMB != 0)
				fAddProperty(Settings, "Memory limit MiB", Environment.m_MemoryLimitMB);
			if (Environment.m_CPULimit != 0.0)
				fAddProperty(Settings, "CPU limit", Environment.m_CPULimit);

			if (!Environment.m_OSDependencies.f_IsEmpty())
				fAddProperty(Settings, "OS dependencies", "{vs}"_f << Environment.m_OSDependencies);

			CStr Status;
			if (Environment.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
				Status = AnsiEncoding.f_StatusError(Environment.m_Status);
			else if (Environment.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Warning)
				Status = AnsiEncoding.f_StatusWarning(Environment.m_Status);
			else
				Status = AnsiEncoding.f_StatusNormal(Environment.m_Status);

			TableRenderer.f_AddRow(EnvironmentName, CAppManagerInterface::fs_EnvironmentTypeToStr(Environment.m_Type), Status, "{vs}"_f << Environment.m_Applications, Settings);
		}

		TableRenderer.f_Output(_Params);

		co_return 0;
	}

	TCFuture<bool> CAppManagerActor::fp_CommandLineProgress(NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine, bool _bConnected, CStr _Output, bool _bError)
	{
		if (_bConnected)
		{
			auto Result = co_await (_bError ? _pCommandLine->f_StdErr(_Output) : _pCommandLine->f_StdOut(_Output)).f_Timeout(10.0, "Timed out writing to the command line").f_Wrap();
			if (Result)
				co_return true;

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Stopped reporting to the command line: {}", Result.f_GetExceptionStr());
		}

		if (_bError)
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "{}", _Output.f_Trim());
		else
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", _Output.f_Trim());

		co_return false;
	}
}
