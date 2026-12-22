// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"
#include "Malterlib_Cloud_App_AppManager_ContainerRuntime.h"

namespace NMib::NCloud
{
	bool fg_AppManager_ContainerSharesHostName(NContainer::TCVector<NStr::CStr> const &_ExtraArguments, NStr::CStr const &_Network)
	{
		// In Docker's comma-separated network syntax, use the last name field after trimming and case folding.
		auto fSharesNetworkHostName = [](NStr::CStr const &_Value)
			{
				if (_Value.f_Find("=") < 0)
					return _Value.f_StartsWith("container:") || _Value == "host";

				NStr::CStr Name;
				for (auto &Field : _Value.f_Split(","))
				{
					NStr::CStr Trimmed = Field.f_Trim().f_LowerCase();
					if (Trimmed.f_GetLen() >= 2 && Trimmed.f_StartsWith("\"") && Trimmed.f_EndsWith("\""))
						Trimmed = Trimmed.f_Extract(1, Trimmed.f_GetLen() - 2);

					aint iEquals = Trimmed.f_Find("=");
					if (iEquals < 0)
						continue;

					NStr::CStr Key = Trimmed.f_Left(iEquals).f_Trim();
					NStr::CStr NetworkValue = Trimmed.f_Extract(iEquals + 1).f_Trim();
					if (Key == "name")
						Name = NetworkValue;
				}

				return Name.f_StartsWith("container:") || Name == "host";
			}
		;

		if (fSharesNetworkHostName(_Network))
			return true;

		auto fOptionValue = [&](umint _iArgument, NStr::CStr const &_Option, NStr::CStr &o_Value)
			{
				auto &Argument = _ExtraArguments[_iArgument];
				if (Argument.f_StartsWith(_Option + "="))
				{
					o_Value = Argument.f_Extract(_Option.f_GetLen() + 1);
					return true;
				}

				if (Argument == _Option && _iArgument + 1 < _ExtraArguments.f_GetLen())
				{
					o_Value = _ExtraArguments[_iArgument + 1];
					return true;
				}

				return false;
			}
		;

		// Follow Docker's last-option precedence for --uts.
		NStr::CStr UTS;
		for (umint iArgument = 0; iArgument < _ExtraArguments.f_GetLen(); ++iArgument)
		{
			NStr::CStr Value;
			if (fOptionValue(iArgument, "--uts", Value))
				UTS = Value;

			if ((fOptionValue(iArgument, "--network", Value) || fOptionValue(iArgument, "--net", Value)) && fSharesNetworkHostName(Value))
				return true;
		}

		return UTS == "host";
	}

	NContainer::TCVector<NStr::CStr> fg_AppManager_BuildContainerRunArguments(CAppManagerContainerLaunch const &_Launch)
	{
		using namespace NMib::NStr;

		TCVector<CStr> Arguments;

		Arguments.f_Insert("run");
		Arguments.f_Insert("--name");
		Arguments.f_Insert(_Launch.m_ContainerName);
		Arguments.f_Insert("--interactive");

		if (!_Launch.m_Owner.f_IsEmpty())
		{
			Arguments.f_Insert("--label");
			Arguments.f_Insert("{}={}"_f << gc_pContainerOwnerLabel << _Launch.m_Owner);
		}

		// Use an init process to reap orphaned application processes.
		Arguments.f_Insert("--init");

		// Run the agent as root inside the container so it can install packages and create application accounts even if the image specifies
		// a different user.
		Arguments.f_Insert("--user");
		Arguments.f_Insert("0:0");

		if (!_Launch.m_Hostname.f_IsEmpty())
		{
			Arguments.f_Insert("--hostname");
			Arguments.f_Insert(_Launch.m_Hostname);
		}

		if (_Launch.m_bReadOnly)
		{
			Arguments.f_Insert("--read-only");

			// Mount a writable /tmp when the root is read-only. The host can still swap memory-backed pages.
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

		for (auto &Mount : _Launch.m_ReadOnlyMounts)
		{
			Arguments.f_Insert("--volume");
			Arguments.f_Insert("{}:{}:ro"_f << _Launch.m_ReadOnlyMounts.fs_GetKey(Mount) << Mount);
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

		// When Docker itself stops, as in a reboot or an upgrade of Docker, it stops the container and kills it after 10 seconds by default, while the
		// agent gives its applications 75 seconds to stop.
		Arguments.f_Insert("--stop-timeout");
		Arguments.f_Insert("80");

		// Use SIGTERM for graceful stop because the image can supply a different signal.
		Arguments.f_Insert("--stop-signal");
		Arguments.f_Insert("SIGTERM");

		// Rotate the runtime's copies of application output because AppManager already keeps its own logs.
		Arguments.f_Insert("--log-driver");
		Arguments.f_Insert("local");

		for (auto &Argument : _Launch.m_ExtraArguments)
			Arguments.f_Insert(Argument);

		Arguments.f_Insert("--entrypoint");
		Arguments.f_Insert(_Launch.m_Executable);

		Arguments.f_Insert(_Launch.m_Image);

		for (auto &Parameter : _Launch.m_Parameters)
			Arguments.f_Insert(Parameter);

		return Arguments;
	}

	bool fg_AppManager_ContainerErrorReportsMissing(NStr::CStr const &_ErrorOutput)
	{
		return _ErrorOutput.f_Find("No such container") >= 0;
	}

	NStr::CStr fg_AppManager_EnvironmentContainerName(NStr::CStr const &_TransformedEnvironmentName)
	{
		using namespace NMib::NStr;

		return "mib-env-{}"_f << _TransformedEnvironmentName;
	}

	// Reserve a separate prefix for cleanup containers because a retry force-removes the cleanup container by name.
	NStr::CStr fg_AppManager_DataDeleteContainerName(NStr::CStr const &_TransformedEnvironmentName)
	{
		using namespace NMib::NStr;

		return "mib-envdel-{}"_f << _TransformedEnvironmentName;
	}
}

namespace NMib::NCloud::NAppManager
{
	CContainerRuntime::CContainerRuntime(CStr const &_RootDirectory)
		: m_RootDirectory(_RootDirectory)
	{
	}

	// The client inherits the environment for settings such as the Docker context in HOME
	CProcessLaunchParams CContainerRuntime::f_LaunchParams(TCVector<CStr> &&_Arguments, CStr const &_WorkingDirectory) const
	{
		CProcessLaunchParams LaunchParams = CProcessLaunchParams::fs_LaunchExecutable(m_Executable, fg_Move(_Arguments), _WorkingDirectory, {});
		LaunchParams.m_bAllowExecutableLocate = true;
		LaunchParams.m_bMergeEnvironment = true;

		return LaunchParams;
	}

	CProcessLaunchActor::CSimpleLaunch CContainerRuntime::f_Command(TCVector<CStr> &&_Arguments, CStr const &_LogName) const
	{
		CProcessLaunchActor::CSimpleLaunch Launch(f_LaunchParams(fg_Move(_Arguments), m_RootDirectory), CProcessLaunchActor::ESimpleLaunchFlag_None);
		Launch.m_LogName = _LogName;

		return Launch;
	}

	bool CContainerRuntime::f_ReportsMissingContainer(CStr const &_ErrorOutput) const
	{
		return fg_AppManager_ContainerErrorReportsMissing(_ErrorOutput);
	}
}
