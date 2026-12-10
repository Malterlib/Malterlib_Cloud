// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/CommandLine/TableRenderer>
#include <Mib/Cryptography/RandomID>
#include <Mib/Cryptography/UUID>

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/File/FileBeneath>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud
{
	namespace
	{
		// Replace invalid DNS-label characters and trim hyphens from both ends.
		NStr::CStr fg_SanitizeHostNameLabel(NStr::CStr const &_Name)
		{
			NStr::CStr Sanitized;
			for (ch8 const *pChar = _Name.f_GetStr(); *pChar; ++pChar)
			{
				ch8 Char = *pChar;
				bool bValid = (Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9') || Char == '-';

				ch8 Append[2] = {bValid ? Char : ch8('-'), 0};
				Sanitized += Append;
			}

			while (Sanitized.f_StartsWith("-"))
				Sanitized = Sanitized.f_Extract(1);
			while (Sanitized.f_EndsWith("-"))
				Sanitized = Sanitized.f_Left(Sanitized.f_GetLen() - 1);

			return Sanitized;
		}
	}

	// Returns one DNS label of at most 63 bytes. Prefix the environment label with the sanitized computer name when any of that name remains.
	// Append a hash of both inputs if either name is truncated or sanitizing changes the environment name. Distributed host IDs distinguish
	// pairs even when their display names match.
	NStr::CStr fg_AppManager_EnvironmentHostName(NStr::CStr const &_ComputerName, NStr::CStr const &_EnvironmentName)
	{
		using namespace NStr;

		constexpr umint c_MaxLabelLength = 63;
		constexpr umint c_MaxEnvironmentLength = c_MaxLabelLength - 17;

		CStr FullComputer = fg_SanitizeHostNameLabel(_ComputerName);
		CStr Environment = fg_SanitizeHostNameLabel(_EnvironmentName);
		if
		(
			Environment != _EnvironmentName
			|| Environment.f_GetLen() > c_MaxEnvironmentLength
			|| (!FullComputer.f_IsEmpty() && FullComputer.f_GetLen() + 1 + Environment.f_GetLen() > c_MaxLabelLength)
		)
		{
			CStr HashData = _ComputerName + "\n" + _EnvironmentName;
			CStr Hash = NCryptography::CHash_SHA256::fs_DigestFromData(HashData.f_GetStr(), HashData.f_GetLen()).f_GetString().f_Left(12);
			if (Environment.f_GetLen() + 1 + Hash.f_GetLen() > c_MaxEnvironmentLength)
				Environment = fg_SanitizeHostNameLabel(Environment.f_Left(c_MaxEnvironmentLength - 1 - Hash.f_GetLen()));

			Environment = Environment.f_IsEmpty() ? Hash : CStr("{}-{}"_f << Environment << Hash);
		}

		CStr Computer = fg_SanitizeHostNameLabel(FullComputer.f_Left(c_MaxLabelLength - Environment.f_GetLen() - 1));
		if (Computer.f_IsEmpty())
			return Environment;

		return "{}-{}"_f << Computer << Environment;
	}

	// Docker rejects an explicit host name when sharing the host UTS namespace or another container's network. Renaming inside the host UTS
	// namespace would rename the host. With host networking, Docker can copy the host's hosts file when no extra hosts are supplied. Extra
	// arguments can select these modes.
	bool fg_AppManager_ContainerSharesHostName(NContainer::TCVector<NStr::CStr> const &_ExtraArguments, NStr::CStr const &_Network)
	{
		// Docker parses the key=value network syntax as CSV. Use the last name field after trimming and case folding.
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

		// Use the last --uts option, matching Docker's precedence.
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

	// Returns encoded AutoUpdate settings or an empty string for monitoring only. Local agents share the host OS, and read-only containers
	// cannot install packages. The guest reads the reboot schedule in its own time zone.
	NStr::CStr fg_AppManager_EnvironmentAgentAutoUpdateConfig(CAppManagerInterface::EEnvironmentType _Type, bool _bReadOnly, NEncoding::CEJsonSortedYaml const &_HostConfig)
	{
		using namespace NMib::NEncoding;

		if (_Type == CAppManagerInterface::EEnvironmentType_Local || (_Type == CAppManagerInterface::EEnvironmentType_Container && _bReadOnly))
			return {};

		if (auto pAutoUpdate = _HostConfig.f_GetMember("AutoUpdate", EJsonType_Object))
			return CEJsonSorted::fs_FromCompatible(*pAutoUpdate).f_ToString();

		return {};
	}

	bool fg_AppManager_EnvironmentAgentAutomaticReboot(CAppManagerInterface::EEnvironmentType _Type, bool _bReadOnly, NEncoding::CEJsonSortedYaml const &_HostConfig)
	{
		using namespace NMib::NEncoding;

		if (_Type == CAppManagerInterface::EEnvironmentType_Local || (_Type == CAppManagerInterface::EEnvironmentType_Container && _bReadOnly))
			return false;

		if (auto pAutoUpdate = _HostConfig.f_GetMember("AutoUpdate", EJsonType_Object))
			return pAutoUpdate->f_GetMemberValue("AutomaticReboot", false).f_Boolean();

		return false;
	}

	// Replaces guest control characters, including UTF-8 C1 controls, with '?', except for tabs and line feeds. Truncates to at most _MaxLength
	// bytes at a character boundary.
	NStr::CStr fg_AppManager_SanitizeGuestText(NStr::CStr const &_Text, umint _MaxLength)
	{
		umint Length = _Text.f_GetLen();
		if (Length > _MaxLength)
		{
			Length = _MaxLength;
			while (Length && (uint8(_Text.f_GetStr()[Length]) & 0xC0) == 0x80)
				--Length;
		}

		ch8 const *pText = _Text.f_GetStr();
		NContainer::TCVector<ch8> Sanitized;
		Sanitized.f_SetLen(Length);
		umint nSanitized = 0;
		for (umint iText = 0; iText < Length; ++iText)
		{
			uint8 Byte = uint8(pText[iText]);
			if (Byte == 0xC2 && iText + 1 < Length && uint8(pText[iText + 1]) >= 0x80 && uint8(pText[iText + 1]) <= 0x9F)
			{
				Sanitized[nSanitized++] = '?';
				++iText;
			}
			else if ((Byte < 0x20 && Byte != '\n' && Byte != '\t') || Byte == 0x7F)
				Sanitized[nSanitized++] = '?';
			else
				Sanitized[nSanitized++] = ch8(Byte);
		}

		return NStr::CStr(Sanitized.f_GetArray(), nSanitized);
	}

	// Other host accounts can't create the socket directories first, which would block the listen, in the AppManager's root directory or /var/run,
	// but they can in the temporary directory that a non-root AppManager falls back to when a socket path in its root directory is too long. The
	// socket directory is dedicated to the socket, so mounting it into a container exposes no other AppManager files. A VM guest agent listens on
	// the same path in the guest, so that the connection tickets of the listen name a path that works on both sides.
	auto fg_AppManager_EnvironmentSocketDirectory(NStr::CStr const &_RootDirectory, NStr::CStr const &_EnvironmentName, bool _bContainer, bool _bRunningAsRoot)
		-> CAppManagerEnvironmentSocketDirectory
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		static NCryptography::CUniversallyUniqueIdentifier s_SocketDirectoryUUID("8F90EF58-4429-4746-B84B-E681D694E60E", NCryptography::EUniversallyUniqueIdentifierFormat_Bare);

		// The path component distinguishes AppManager installations and their environments and leaves room within the socket path limit.
		CStr Name = NCryptography::fg_GetHashedUuidString(_RootDirectory / _EnvironmentName, s_SocketDirectoryUUID, NCryptography::EUniversallyUniqueIdentifierFormat_AlphaNum).f_Left(16);

		auto fDirectory = [&](CStr const &_Parent, bool _bShared)
			{
				CAppManagerEnvironmentSocketDirectory Directory;
				if (_bShared)
					Directory.m_SharedDirectory = _Parent;
				Directory.m_EnvironmentDirectory = _Parent / Name;
				Directory.m_SocketDirectory = _bContainer ? Directory.m_EnvironmentDirectory / "Socket" : Directory.m_EnvironmentDirectory;
				Directory.m_SocketPath = Directory.m_SocketDirectory / "Agent.socket";
				return Directory;
			}
		;

		auto Directory = fDirectory(_RootDirectory / "Sockets", true);
		if (Directory.m_SocketPath.f_GetLen() <= NSys::NNetwork::fg_GetMaxUnixSocketNameLength())
			return Directory;

		if (_bRunningAsRoot)
			return fDirectory("/var/run/MalterlibAppManager", true);

		return fDirectory(CFile::fs_GetRawTemporaryDirectory(), false);
	}

	// Blocks on filesystem access. Check the parent of the container's socket mount without following links. On POSIX, verify that it belongs to
	// the AppManager user before restricting traversal to that account. The shared and socket directories stay traversable for clients such as
	// VM windows.
	void fg_AppManager_PrepareEnvironmentSocketDirectory(CAppManagerEnvironmentSocketDirectory const &_Directory)
	{
		using namespace NMib::NStr;
		using namespace NMib::NFile;

		if (!_Directory.m_SharedDirectory.f_IsEmpty())
			NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_SharedDirectory);

		if (_Directory.m_SocketDirectory != _Directory.m_EnvironmentDirectory)
		{
			CStr const &PrivateDirectory = _Directory.m_EnvironmentDirectory;
			constexpr EFileAttrib c_PrivateAttributes = EFileAttrib_UnixAttributesValid | EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute;

			if (!CFile::fs_FileExists(PrivateDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
				CFile::fs_CreateDirectory(PrivateDirectory, c_PrivateAttributes, c_PrivateAttributes);

			EFileAttrib Attributes = CFile::fs_GetAttributesOnLink(PrivateDirectory);
			if ((Attributes & EFileAttrib_Link) || !(Attributes & EFileAttrib_Directory))
				DMibError("Environment socket directory '{}' is not a directory"_f << PrivateDirectory);

#ifndef DPlatformFamily_Windows
			CStr Owner = CFile::fs_GetOwnerOnLink(PrivateDirectory);
			CStr User = NSys::fg_UserManagement_GetProcessEffectiveUserName();
			if (Owner != User)
				DMibError("Environment socket directory '{}' is owned by '{}' instead of '{}'"_f << PrivateDirectory << Owner << User);
#endif

			// The temporary fallback assumes its parent directory protects the AppManager user's entries from replacement by other users.
			CFile::fs_SetAttributes(PrivateDirectory, c_PrivateAttributes);
		}

		NConcurrency::CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(_Directory.m_SocketDirectory);
	}
}

namespace NMib::NCloud::NAppManager
{
	void CAppManagerActor::CEnvironment::f_SetStatus(CStr const &_Status, CAppManagerInterface::EStatusSeverity _Severity)
	{
		m_Status = _Status;
		m_StatusSeverity = _Severity;

		m_pThis->fp_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment>(fg_Explicit(this)), _Status, _Severity)
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to report environment sensor status")
		;
	}

	TCFuture<void> CAppManagerActor::fp_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment> _pEnvironment, CStr _Status, CAppManagerInterface::EStatusSeverity _Severity)
	{
		if (!mp_bEnableApplicationStatusSensors)
			co_return {};

		auto OnResume = co_await fg_OnResume
			(
				[_pEnvironment]() -> CExceptionPointer
				{
					if (_pEnvironment->m_bDeleted)
						return DMibErrorInstance("Environment was deleted");

					return nullptr;
				}
			)
		;

		if (!_pEnvironment->m_StatusSensorReporter.m_fReportReadings)
		{
			auto SequenceSubscription = co_await _pEnvironment->m_StatusSensorReporterSequencer.f_Sequence();
			if (!_pEnvironment->m_StatusSensorReporter.m_fReportReadings)
			{
				CDistributedAppSensorReporter::CSensorInfo SensorInfo;
				SensorInfo.m_Identifier = "org.malterlib.appmanager.environment.status";
				SensorInfo.m_Name = "Environment Status";
				SensorInfo.m_IdentifierScope = _pEnvironment->m_Name;
				SensorInfo.m_Type = NConcurrency::CDistributedAppSensorReporter::ESensorDataType_Status;

				_pEnvironment->m_StatusSensorReporter = co_await fp_OpenSensorReporter(fg_Move(SensorInfo));
			}
		}

		if (!_pEnvironment->m_StatusSensorReporter.m_fReportReadings)
			co_return {};

		auto NewStatus = CDistributedAppSensorReporter::CStatus
			{
				.m_Severity = [&]
				{
					switch (_Severity)
					{
					case CAppManagerInterface::EStatusSeverity_None: return CDistributedAppSensorReporter::EStatusSeverity_Ok;
					case CAppManagerInterface::EStatusSeverity_Warning: return CDistributedAppSensorReporter::EStatusSeverity_Info;
					case CAppManagerInterface::EStatusSeverity_Error: return CDistributedAppSensorReporter::EStatusSeverity_Error;
					}

					return CDistributedAppSensorReporter::EStatusSeverity_Info;
				}
				()
				, .m_Description = _Status
			}
		;

		if (_pEnvironment->m_LastReporterSensorStatus && NewStatus == *_pEnvironment->m_LastReporterSensorStatus)
			co_return {};

		_pEnvironment->m_LastReporterSensorStatus = NewStatus;

		TCVector<CDistributedAppSensorReporter::CSensorReading> Readings;
		Readings.f_Insert().m_Data = fg_Move(NewStatus);

		co_await _pEnvironment->m_StatusSensorReporter.m_fReportReadings(fg_Move(Readings));

		co_return {};
	}

	bool CAppManagerActor::CEnvironment::f_IsStarted() const
	{
		return m_bStarted && m_AgentInterface;
	}

	// Container and VM updates defer host reboots and environment stops only within CAppManagerGuestDeferral. A Local agent's updates count as
	// host work.
	bool CAppManagerActor::CEnvironment::f_AgentUpdateDefers() const
	{
		if (m_AgentUpdateInProgress.f_IsEmpty())
			return false;

		if (m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
			return true;

		return m_AgentUpdateDeferral.f_Defers(CAppManagerGuestDeferral::fs_Now());
	}

	// A stop that closed update admission waits for an update in progress, in a container or VM until _GuestDeferralsEnd, a deadline from
	// CAppManagerGuestDeferral::fs_Now that the stop sets: the deferral of an update that continues an earlier one can end as the update starts.
	bool CAppManagerActor::CEnvironment::f_AgentUpdateDefersStop(fp64 _GuestDeferralsEnd) const
	{
		if (m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
			return f_AgentUpdateDefers();

		return !m_AgentUpdateInProgress.f_IsEmpty() && CAppManagerGuestDeferral::fs_Now() < _GuestDeferralsEnd;
	}

	// Once a stop begins, refuse new file applies because the stop would interrupt them. Closed update admission doesn't refuse them: every file
	// apply belongs to an update or install that the stops closing admission wait for.
	void CAppManagerActor::CEnvironment::f_EndHostStaging()
	{
		if (--m_nHostStagings != 0)
			return;

		auto Waits = fg_Move(m_OnHostStagingsEnded);
		for (auto &Promise : Waits)
			Promise.f_SetResult();
	}

	// An --environment-start or --environment-restart supersedes the --environment-stops that wait, so it reopens the file applies and other guest
	// work that their closures refuse at once, instead of when those stops see the start after their idle waits.
	umint CAppManagerActor::CEnvironment::f_CountExplicitStart()
	{
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithExplicitStart)
				pClosure->f_End();
		}

		return ++m_nExplicitStarts;
	}

	// An explicit start keeps the manual-stop mark that it clears, or that an overlapping start cleared, for a shutdown that ends it. An explicit
	// start that succeeds discards that mark, so a start that begins after the success has no mark to keep. Returns whether the start keeps one,
	// and then counts it in m_nStartsKeepingStopMark.
	bool CAppManagerActor::CEnvironment::f_BeginStartKeepingStopMark()
	{
		if (m_bStoppedManually)
			m_nSucceededStartsAtStopMarkClear = m_nSucceededExplicitStarts;
		else if (!m_nStartsKeepingStopMark || m_nSucceededStartsAtStopMarkClear != m_nSucceededExplicitStarts)
			return false;

		++m_nStartsKeepingStopMark;
		return true;
	}

	// An --environment-stop supersedes the restarts that wait, so it reopens the file applies and other guest work that their closures refuse at
	// once, instead of when those restarts see the stop after their idle waits.
	void CAppManagerActor::CEnvironment::f_CountManualStopRequest()
	{
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithManualStop)
				pClosure->f_End();
		}

		++m_nManualStopRequests;
	}

	// An --environment-stop is pending from its start until it ends, or until an explicit start supersedes it and ends its closure
	bool CAppManagerActor::CEnvironment::f_ManualStopPending() const
	{
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithExplicitStart && !pClosure->m_bEnded)
				return true;
		}

		return false;
	}

	bool CAppManagerActor::CEnvironment::f_RefusesFileApplies() const
	{
		return m_bStopping || m_bStartAbortRequested || f_GuestWorkClosed();
	}

	// A removal that stops a manually stopped environment again closes the guest work only while the environment stays stopped manually, so an
	// explicit start reopens it at once instead of at the next check of the removal.
	bool CAppManagerActor::CEnvironment::f_GuestWorkClosed() const
	{
		if (m_nGuestWorkClosed || (m_nStoppedGuestWorkClosed && m_bStoppedManually))
			return true;

		if (m_FileApplyClosures.f_IsEmpty())
			return false;

		fp64 Now = CAppManagerGuestDeferral::fs_Now();
		for (auto *pClosure : m_FileApplyClosures)
		{
			if (Now >= pClosure->m_Deadline)
				return true;
		}

		return false;
	}

	// An empty update description ends its deferral.
	void CAppManagerActor::CEnvironment::f_SetAgentUpdateInProgress(CStr &&_Description)
	{
		m_AgentUpdateDeferral.f_Update(!_Description.f_IsEmpty(), CAppManagerGuestDeferral::fs_Now());
		m_AgentUpdateInProgress = fg_Move(_Description);
	}

	void CAppManagerActor::fp_BuildCommandLine_Environments(CDistributedAppCommandLineSpecification &o_CommandLine)
	{
		auto EnvironmentManagement = o_CommandLine.f_AddSection("Environment Management", "Commands to manage AppManager launch environments (containers and virtual machines).");

		auto NameOption = "Name"_o=
			{
				"Names"_o= _o["--name"]
				, "Type"_o= ""
				, "Description"_o= "Unique name of the environment."
			}
		;
		auto SettingsOption_AgentApplication = "AgentApplication?"_o=
			{
				"Names"_o= _o["--agent-application"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Name of the application that provides the AppManager agent executable for the environment.\n"
				"When empty, container and VM environments default to the SelfUpdate.<Platform> application\n"
				"matching the guest platform, and local environments run the AppManager executable itself.\n"
				"The SelfUpdate.<Platform> name for the host platform resolves to the self update source\n"
				"application, since host platform distributions install as the self update application.\n"
				"See --application-enable-self-update for installing agent executables for other platforms."
			}
		;
		auto SettingsOption_ParentApplication = "ParentApplication?"_o=
			{
				"Names"_o= _o["--parent-application"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Name of the application whose storage confines the environment storage.\n"
				"The environment storage, with the agent files and the application data of Linux containers, and VM\n"
				"images live inside that application's directory, so they can be placed on encrypted storage by using\n"
				"an application with encryption storage."
			}
		;
		auto SettingsOption_AutoStart = "AutoStart?"_o=
			{
				"Names"_o= _o["--auto-start"]
				, "Type"_o= true
				, "Default"_o= true
				, "Description"_o= "Keep the environment running: start it when it is added or the setting is turned on, when the AppManager starts and again\n"
				"after it stops by itself. --environment-stop keeps it stopped until it is started or restarted manually."
			}
		;
		auto SettingsOption_ContainerRuntime = "ContainerRuntime?"_o=
			{
				"Names"_o= _o["--container-runtime"]
#ifdef DPlatformFamily_macOS
				, "Type"_o= COneOf{"AppleContainer", "Colima"}
				, "Default"_o= "AppleContainer"
#else
				, "Type"_o= COneOf{"Docker"}
				, "Default"_o= "Docker"
#endif
				, "Description"_o= "The container runtime to use.\n"
				"'Colima' runs docker containers in a colima virtual machine owned by the AppManager."
			}
		;
		auto SettingsOption_ContainerImage = "ContainerImage?"_o=
			{
				"Names"_o= _o["--container-image"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "The container image reference to run the environment from."
			}
		;
		auto SettingsOption_ContainerNetwork = "ContainerNetwork?"_o=
			{
				"Names"_o= _o["--container-network"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "The container network mode.\n"
				"Leave empty to use the container runtime's default network, which is shared with the containers of other environments and\n"
				"reaches host services as the runtime allows, as bridge and default do.\n"
				"Other networks than bridge, none and default, like host, container:<Name> or a named network, need the\n"
				"AppManager/EnvironmentHostAccess permission."
			}
		;
		auto SettingsOption_ContainerExtraMounts = "ContainerExtraMounts?"_o=
			{
				"Names"_o= _o["--container-extra-mounts"]
				, "Type"_o=
				{
					"*"_o= ""
				}
				, "Description"_o= "Additional bind mounts for the environment beyond its agent and data storage.\n"
				"Maps host paths to paths inside the environment. Needs the AppManager/EnvironmentHostAccess permission.\n"
				"Example: '{\"/opt/Data\": \"/opt/Data\"}'\n"
			}
		;
		auto SettingsOption_ContainerReadOnly = "ContainerReadOnly?"_o=
			{
				"Names"_o= _o["--container-read-only"]
				, "Type"_o= true
				, "Default"_o= false
				, "Description"_o= "Run the container with a read-only root filesystem, whose writes would otherwise go to\n"
				"the container runtime's own storage, which --parent-application does not confine.\n"
				"The volumes that the image declares, writable extra mounts, mounts in the extra runtime\n"
				"arguments and the output of the container, which the runtime logs, stay outside the\n"
				"data storage of the environment."
			}
		;
		auto SettingsOption_ContainerExtraArguments = "ContainerExtraArguments?"_o=
			{
				"Names"_o= _o["--container-extra-arguments"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "Additional arguments appended to the container run command.\n"
				"Needs the AppManager/EnvironmentHostAccess permission."
			}
		;
		auto SettingsOption_OSDependencies = "OSDependencies?"_o=
			{
				"Names"_o= _o["--os-dependencies"]
				, "Default"_o= _o[]
				, "Type"_o= _o[""]
				, "Description"_o= "Additional OS packages installed inside the environment by the agent, in addition\n"
				"to the OS dependencies of the agent application.\n"
				"Example: '[\"htop\", \"strace\"]'\n"
				"A Local environment installs them on the host, which needs the AppManager/EnvironmentHostAccess permission."
			}
		;
		auto SettingsOption_MemoryLimitMB = "MemoryLimitMB?"_o=
			{
				"Names"_o= _o["--memory-limit"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Memory limit in megabytes for the environment. Set to 0 for no limit."
			}
		;
		auto SettingsOption_CPULimit = "CPULimit?"_o=
			{
				"Names"_o= _o["--cpu-limit"]
				, "Type"_o= 0.0
				, "Default"_o= 0.0
				, "Description"_o= "Number of CPUs the environment may use. Set to 0 for no limit."
			}
		;
		auto SettingsOption_VMImage = "VMImage?"_o=
			{
				"Names"_o= _o["--vm-image"]
				, "Type"_o= ""
				, "Default"_o= ""
				, "Description"_o= "Name of the prepared guest image bundle to run the VM environment from."
			}
		;
		auto SettingsOption_VMBackend = "VMBackend?"_o=
			{
				"Names"_o= _o["--vm-backend"]
#ifdef DPlatformFamily_macOS
				, "Type"_o= COneOf{"MacOSVirtualization", ""}
				, "Default"_o= "MacOSVirtualization"
#else
				, "Type"_o= COneOf{""}
				, "Default"_o= ""
#endif
				, "Description"_o= "The virtualization backend to use."
			}
		;
		auto SettingsOption_VMCPUCount = "VMCPUCount?"_o=
			{
				"Names"_o= _o["--vm-cpu-count"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Number of CPUs for the VM. Set to 0 to use the backend default."
			}
		;
		auto SettingsOption_VMMemoryMB = "VMMemoryMB?"_o=
			{
				"Names"_o= _o["--vm-memory"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Memory in megabytes for the VM. Set to 0 to use the backend default."
			}
		;
		auto SettingsOption_VMDataDiskGB = "VMDataDiskGB?"_o=
			{
				"Names"_o= _o["--vm-data-disk-size"]
				, "Type"_o= 0
				, "Default"_o= 0
				, "Description"_o= "Logical size in gigabytes of the persistent data disk holding the application\n"
				"storage of the VM environment. The disk image is created sparse on the first\n"
				"start and keeps its size afterwards; set to 0 to use the default of 64."
			}
		;

		auto fStripDefault = [](auto &&_Template)
			{
				auto Return = _Template;
				Return.m_Value.f_RemoveMember("Default");
				return Return;
			}
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-add"]
					, "Description"_o= "Adds a launch environment.\n"
					"Applications reference the environment with --launch-environment. Several applications can share one environment."
					, "Options"_o=
					{
						NameOption
						, "Type?"_o=
						{
							"Names"_o= _o["--type"]
							, "Type"_o= COneOf{"Local", "Container", "VM"}
							, "Default"_o= "Container"
							, "Description"_o= "The environment type."
						}
						, SettingsOption_AgentApplication
						, SettingsOption_ParentApplication
						, SettingsOption_AutoStart
						, SettingsOption_ContainerRuntime
						, SettingsOption_ContainerImage
						, SettingsOption_ContainerNetwork
						, SettingsOption_ContainerExtraMounts
						, SettingsOption_ContainerExtraArguments
						, SettingsOption_ContainerReadOnly
						, SettingsOption_OSDependencies
						, SettingsOption_MemoryLimitMB
						, SettingsOption_CPULimit
						, SettingsOption_VMImage
						, SettingsOption_VMBackend
						, SettingsOption_VMCPUCount
						, SettingsOption_VMMemoryMB
						, SettingsOption_VMDataDiskGB
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_AddEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-change-settings"]
					, "Description"_o= "Changes settings for an environment."
					, "Options"_o=
					{
						NameOption
						, fStripDefault(SettingsOption_AgentApplication)
						, fStripDefault(SettingsOption_ParentApplication)
						, fStripDefault(SettingsOption_AutoStart)
						, fStripDefault(SettingsOption_ContainerRuntime)
						, fStripDefault(SettingsOption_ContainerImage)
						, fStripDefault(SettingsOption_ContainerNetwork)
						, fStripDefault(SettingsOption_ContainerExtraMounts)
						, fStripDefault(SettingsOption_ContainerExtraArguments)
						, fStripDefault(SettingsOption_ContainerReadOnly)
						, fStripDefault(SettingsOption_OSDependencies)
						, fStripDefault(SettingsOption_MemoryLimitMB)
						, fStripDefault(SettingsOption_CPULimit)
						, fStripDefault(SettingsOption_VMImage)
						, fStripDefault(SettingsOption_VMBackend)
						, fStripDefault(SettingsOption_VMCPUCount)
						, fStripDefault(SettingsOption_VMMemoryMB)
						, fStripDefault(SettingsOption_VMDataDiskGB)
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ChangeEnvironmentSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-remove"]
					, "Description"_o= "Removes an environment.\n"
					"The environment cannot be removed while applications reference it."
					, "Options"_o=
					{
						NameOption
						, "DeleteApplicationData?"_o=
						{
							"Names"_o= _o["--delete-application-data"]
							, "Default"_o= false
							, "Description"_o= "Delete the storage of the environment, with the application data of a container or VM environment and the\n"
							"files that removed applications kept there. Without it the storage is kept, and an environment added later\n"
							"with the same name, parent application and container runtime uses it. The VM image bundle, with the system\n"
							"disk the guest wrote, is kept either way. The container of a container environment is removed either way, with\n"
							"the changes in its file system outside the storage, like installed OS updates. Docker keeps the volumes that\n"
							"its image declares either way."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RemoveEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-list"]
					, "Description"_o= "List environments."
					, "Options"_o=
					{
						"Name?"_o=
						{
							"Names"_o= _o["--name"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "Only list the environment with this name."
						}
						, "Verbose?"_o=
						{
							"Names"_o= _o["--verbose"]
							, "Default"_o= false
							, "Description"_o= "Show more details."
						}
						, CTableRenderHelper::fs_OutputTypeOption()
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnumEnvironments(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-start"]
					, "Description"_o= "Starts an environment."
					, "Options"_o=
					{
						NameOption
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StartEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-stop"]
					, "Description"_o= "Stops an environment.\n"
					"Applications running in the environment are stopped first."
					, "Options"_o=
					{
						NameOption
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_StopEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-restart"]
					, "Description"_o= "Restarts an environment."
					, "Options"_o=
					{
						NameOption
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_RestartEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-pull"]
					, "Description"_o= "Pulls the newest container image for the environment and recreates the container from it.\n"
					"This resets changes made inside the container filesystem, including OS updates made by an\n"
					"agent inside it; data in the mounted storage is unaffected. The environment is restarted\n"
					"when it was running."
					, "Options"_o=
					{
						NameOption
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_PullEnvironment(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-bash"]
					, "Description"_o= "Prints the command that opens an interactive bash in the environment's container.\n"
					"Run it directly with: `sudo ./AppManager --environment-bash --name Name`"
					, "Options"_o=
					{
						NameOption
						, "Shell?"_o=
						{
							"Names"_o= _o["--shell"]
							, "Type"_o= ""
							, "Default"_o= "/bin/bash"
							, "Description"_o= "The shell to run inside the environment."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnvironmentBash(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

#ifdef DPlatformFamily_macOS
		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--environment-window"]
					, "Description"_o= "Opens a window showing the display of a VM environment, for setting up and\n"
					"debugging the guest system interactively.\n"
					"The AppManager hands the virtual machine over to this command while the window is\n"
					"open: the environment is stopped first, the window hosts the virtual machine, and\n"
					"the environment is started again when the window closes.\n"
					"Closing the window asks the guest to shut down; closing it again forces the stop."
					, "Options"_o=
					{
						NameOption
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_EnvironmentWindow(fg_Move(_Params), fg_Move(_pCommandLine));
				}
				, EDistributedAppCommandFlag_None
				, &fg_AppManager_HandleEnvironmentWindowRequest
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--vm-settings"]
					, "Description"_o= "Shows or changes the settings shared by all VM environments.\n"
					"Changing a value restarts the running VM environments."
					, "Options"_o=
					{
						"Window?"_o=
						{
							"Names"_o= _o["--window"]
							, "Type"_o= true
							, "Description"_o= "Host each VM environment with a window showing the guest display.\n"
							"The window opens in the graphical session of the AppManager; closing the window\n"
							"hides it while the machine keeps running, and clicking the host application in\n"
							"the Dock shows it again. Starts fall back to no window when the AppManager has\n"
							"no graphical session."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_VMSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;

		EnvironmentManagement.f_RegisterDirectCommand
			(
				{
					"Names"_o= _o["--vm-window-run"]
					, "Description"_o= "Hosts a virtual machine with a window from a window host configuration.\n"
					"Used internally by the AppManager for VM environments with the window setting."
					, "Options"_o=
					{
						"Config"_o=
						{
							"Names"_o= _o["--config"]
							, "Type"_o= ""
							, "Description"_o= "Path to the window host configuration file."
						}
					}
				}
				, [](CEJsonSorted &&_Params, CDistributedAppCommandLineClient &_CommandLineClient) -> uint32
				{
					return fg_AppManager_RunVMWindowHost(_Params["Config"].f_String());
				}
			)
		;

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--colima-settings"]
					, "Description"_o= "Shows or changes the sizing of the colima virtual machine shared by all Colima environments.\n"
					"Changing a value restarts the virtual machine and the running Colima environments."
					, "Options"_o=
					{
						"CPUCount?"_o=
						{
							"Names"_o= _o["--cpu-count"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Number of CPUs for the virtual machine. Set to 0 to use the colima default."
						}
						, "MemoryMB?"_o=
						{
							"Names"_o= _o["--memory"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Memory for the virtual machine in megabytes. Set to 0 to use the colima default."
						}
						, "DiskGB?"_o=
						{
							"Names"_o= _o["--disk-size"]
							, "Type"_o= 0
							, "Default"_o= -1
							, "Description"_o= "Disk size for the virtual machine in gigabytes. The disk can only grow.\n"
							"Set to 0 to use the colima default."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_ColimaSettings(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
#endif

		EnvironmentManagement.f_RegisterCommand
			(
				{
					"Names"_o= _o["--vm-image-create"]
					, "Description"_o= "Creates a macOS guest VM image bundle and installs macOS into it from a restore image (IPSW).\n"
					"The image is created under .VMImages in the AppManager root and is referenced from VM environments with --vm-image.\n"
					"Only supported on Apple silicon macOS hosts."
					, "Options"_o=
					{
						NameOption
						, SettingsOption_ParentApplication
						, "RestoreImage"_o=
						{
							"Names"_o= _o["--restore-image"]
							, "Type"_o= ""
							, "Description"_o= "Path to the macOS IPSW restore image to install from."
						}
						, SettingsOption_VMCPUCount
						, SettingsOption_VMMemoryMB
						, "DiskSizeGB?"_o=
						{
							"Names"_o= _o["--disk-size"]
							, "Type"_o= 0
							, "Default"_o= 0
							, "Description"_o= "Size of the guest disk image in gigabytes. Set to 0 to use the default."
						}
						, "ProvisionUsername?"_o=
						{
							"Names"_o= _o["--provision-username"]
							, "Type"_o= ""
							, "Default"_o= "admin"
							, "Description"_o= "Automatically create this user account in the guest on its first boot instead\n"
							"of running the interactive setup assistant, and use it to set up the environment\n"
							"agent through SSH.\n"
							"The provisioning is stored in the image bundle and applied by the first start\n"
							"of an environment or environment window using the image.\n"
							"Set to an empty string to disable provisioning and set the guest up manually\n"
							"with --environment-window. An environment then starts only with an agent that\n"
							"the environment installed in the guest while the image had provisioning.\n"
							"Requires a macOS 27 host and a macOS 27 restore image; earlier guests ignore\n"
							"the provisioning and boot into the setup assistant."
						}
						, "ProvisionPassword?"_o=
						{
							"Names"_o= _o["--provision-password"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "The password for the provisioned user account.\n"
							"A random password is generated when left empty.\n"
							"Stored in Provisioning.json inside the image bundle."
						}
						, "ProvisionFullName?"_o=
						{
							"Names"_o= _o["--provision-full-name"]
							, "Type"_o= ""
							, "Default"_o= ""
							, "Description"_o= "The full name for the provisioned user account. Defaults to the username."
						}
						, "ProvisionAutoLogin?"_o=
						{
							"Names"_o= _o["--provision-auto-login"]
							, "Type"_o= true
							, "Default"_o= true
							, "Description"_o= "Log the provisioned user in automatically when the guest starts."
						}
						, "ProvisionEnableSSH?"_o=
						{
							"Names"_o= _o["--provision-enable-ssh"]
							, "Type"_o= true
							, "Default"_o= true
							, "Description"_o= "Enable Remote Login (SSH) in the guest for the provisioned user."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_CreateVMImage(fg_Move(_Params), fg_Move(_pCommandLine));
				}
			)
		;
	}

	bool CAppManagerActor::CEnvironmentSettings::f_ParseSettings(CEJsonSorted const &_Params, EEnvironmentSetting &o_ChangedSettings, CStr &o_Error)
	{
		if (auto *pValue = _Params.f_GetMember("Type"))
		{
			auto Type = CAppManagerInterface::fs_EnvironmentTypeFromStr(pValue->f_String());
			if (!Type)
			{
				o_Error = fg_Format("'{}' is not a valid environment type. Valid types are: Local, Container, VM", pValue->f_String());
				return false;
			}

			o_ChangedSettings |= EEnvironmentSetting_Type;
			m_Type = *Type;
		}

		if (auto *pValue = _Params.f_GetMember("AgentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
			m_AgentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ParentApplication"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
			m_ParentApplication = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("AutoStart"))
		{
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
			m_bAutoStart = pValue->f_Boolean();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerRuntime"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
			m_ContainerRuntime = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerImage"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerImage;
			m_ContainerImage = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerNetwork"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
			m_ContainerNetwork = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerExtraMounts"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
			m_ContainerExtraMounts.f_Clear();
			for (auto &Mount : pValue->f_Object())
				m_ContainerExtraMounts[Mount.f_Name()] = Mount.f_Value().f_String();
		}

		if (auto *pValue = _Params.f_GetMember("ContainerExtraArguments"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
			m_ContainerExtraArguments.f_Clear();
			for (auto &Argument : pValue->f_Array())
				m_ContainerExtraArguments.f_Insert(Argument.f_String());
		}

		if (auto *pValue = _Params.f_GetMember("ContainerReadOnly"))
		{
			o_ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
			m_bContainerReadOnly = pValue->f_Boolean();
		}

		if (auto *pValue = _Params.f_GetMember("OSDependencies"))
		{
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
			m_OSDependencies.f_Clear();
			for (auto &Package : pValue->f_Array())
				m_OSDependencies.f_Insert(Package.f_String());
		}

		if (auto *pValue = _Params.f_GetMember("MemoryLimitMB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_MemoryLimit;
			m_MemoryLimitMB = (uint64)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("CPULimit"))
		{
			o_ChangedSettings |= EEnvironmentSetting_CPULimit;
			m_CPULimit = pValue->f_AsFloat();
		}

		if (auto *pValue = _Params.f_GetMember("VMImage"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMImage;
			m_VMImage = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("VMBackend"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMBackend;
			m_VMBackend = pValue->f_String();
		}

		if (auto *pValue = _Params.f_GetMember("VMCPUCount"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMCPUCount;
			m_VMCPUCount = (uint32)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("VMMemoryMB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
			m_VMMemoryMB = (uint64)pValue->f_AsInteger();
		}

		if (auto *pValue = _Params.f_GetMember("VMDataDiskGB"))
		{
			o_ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;
			m_VMDataDiskGB = (uint64)pValue->f_AsInteger();
		}

		return true;
	}

	void CAppManagerActor::CEnvironmentSettings::f_ApplySettings(EEnvironmentSetting _ChangedSettings, CEnvironmentSettings const &_Source)
	{
		if (_ChangedSettings & EEnvironmentSetting_Type)
			m_Type = _Source.m_Type;
		if (_ChangedSettings & EEnvironmentSetting_AgentApplication)
			m_AgentApplication = _Source.m_AgentApplication;
		if (_ChangedSettings & EEnvironmentSetting_ParentApplication)
			m_ParentApplication = _Source.m_ParentApplication;
		if (_ChangedSettings & EEnvironmentSetting_AutoStart)
			m_bAutoStart = _Source.m_bAutoStart;
		if (_ChangedSettings & EEnvironmentSetting_ContainerRuntime)
			m_ContainerRuntime = _Source.m_ContainerRuntime;
		if (_ChangedSettings & EEnvironmentSetting_ContainerImage)
			m_ContainerImage = _Source.m_ContainerImage;
		if (_ChangedSettings & EEnvironmentSetting_ContainerNetwork)
			m_ContainerNetwork = _Source.m_ContainerNetwork;
		if (_ChangedSettings & EEnvironmentSetting_ContainerExtraMounts)
			m_ContainerExtraMounts = _Source.m_ContainerExtraMounts;
		if (_ChangedSettings & EEnvironmentSetting_ContainerExtraArguments)
			m_ContainerExtraArguments = _Source.m_ContainerExtraArguments;
		if (_ChangedSettings & EEnvironmentSetting_ContainerReadOnly)
			m_bContainerReadOnly = _Source.m_bContainerReadOnly;
		if (_ChangedSettings & EEnvironmentSetting_OSDependencies)
			m_OSDependencies = _Source.m_OSDependencies;
		if (_ChangedSettings & EEnvironmentSetting_MemoryLimit)
			m_MemoryLimitMB = _Source.m_MemoryLimitMB;
		if (_ChangedSettings & EEnvironmentSetting_CPULimit)
			m_CPULimit = _Source.m_CPULimit;
		if (_ChangedSettings & EEnvironmentSetting_VMImage)
			m_VMImage = _Source.m_VMImage;
		if (_ChangedSettings & EEnvironmentSetting_VMBackend)
			m_VMBackend = _Source.m_VMBackend;
		if (_ChangedSettings & EEnvironmentSetting_VMCPUCount)
			m_VMCPUCount = _Source.m_VMCPUCount;
		if (_ChangedSettings & EEnvironmentSetting_VMMemoryMB)
			m_VMMemoryMB = _Source.m_VMMemoryMB;
		if (_ChangedSettings & EEnvironmentSetting_VMDataDiskGB)
			m_VMDataDiskGB = _Source.m_VMDataDiskGB;
	}

	void CAppManagerActor::CEnvironmentSettings::f_FromInterfaceSettings(CAppManagerInterface::CEnvironmentSettings const &_Settings, EEnvironmentSetting &o_ChangedSettings)
	{
		if (_Settings.m_Type)
		{
			m_Type = *_Settings.m_Type;
			o_ChangedSettings |= EEnvironmentSetting_Type;
		}
		if (_Settings.m_AgentApplication)
		{
			m_AgentApplication = *_Settings.m_AgentApplication;
			o_ChangedSettings |= EEnvironmentSetting_AgentApplication;
		}
		if (_Settings.m_ParentApplication)
		{
			m_ParentApplication = *_Settings.m_ParentApplication;
			o_ChangedSettings |= EEnvironmentSetting_ParentApplication;
		}
		if (_Settings.m_AutoStart)
		{
			m_bAutoStart = *_Settings.m_AutoStart;
			o_ChangedSettings |= EEnvironmentSetting_AutoStart;
		}
		if (_Settings.m_ContainerRuntime)
		{
			m_ContainerRuntime = *_Settings.m_ContainerRuntime;
			o_ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
		}
		if (_Settings.m_ContainerImage)
		{
			m_ContainerImage = *_Settings.m_ContainerImage;
			o_ChangedSettings |= EEnvironmentSetting_ContainerImage;
		}
		if (_Settings.m_ContainerNetwork)
		{
			m_ContainerNetwork = *_Settings.m_ContainerNetwork;
			o_ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
		}
		if (_Settings.m_ContainerExtraMounts)
		{
			m_ContainerExtraMounts = *_Settings.m_ContainerExtraMounts;
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
		}
		if (_Settings.m_ContainerExtraArguments)
		{
			m_ContainerExtraArguments = *_Settings.m_ContainerExtraArguments;
			o_ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
		}
		if (_Settings.m_ContainerReadOnly)
		{
			m_bContainerReadOnly = *_Settings.m_ContainerReadOnly;
			o_ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
		}
		if (_Settings.m_OSDependencies)
		{
			m_OSDependencies = *_Settings.m_OSDependencies;
			o_ChangedSettings |= EEnvironmentSetting_OSDependencies;
		}
		if (_Settings.m_MemoryLimitMB)
		{
			m_MemoryLimitMB = *_Settings.m_MemoryLimitMB;
			o_ChangedSettings |= EEnvironmentSetting_MemoryLimit;
		}
		if (_Settings.m_CPULimit)
		{
			m_CPULimit = *_Settings.m_CPULimit;
			o_ChangedSettings |= EEnvironmentSetting_CPULimit;
		}
		if (_Settings.m_VMImage)
		{
			m_VMImage = *_Settings.m_VMImage;
			o_ChangedSettings |= EEnvironmentSetting_VMImage;
		}
		if (_Settings.m_VMBackend)
		{
			m_VMBackend = *_Settings.m_VMBackend;
			o_ChangedSettings |= EEnvironmentSetting_VMBackend;
		}
		if (_Settings.m_VMCPUCount)
		{
			m_VMCPUCount = *_Settings.m_VMCPUCount;
			o_ChangedSettings |= EEnvironmentSetting_VMCPUCount;
		}
		if (_Settings.m_VMMemoryMB)
		{
			m_VMMemoryMB = *_Settings.m_VMMemoryMB;
			o_ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
		}
		if (_Settings.m_VMDataDiskGB)
		{
			m_VMDataDiskGB = *_Settings.m_VMDataDiskGB;
			o_ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;
		}
	}

	auto CAppManagerActor::CEnvironmentSettings::f_ChangedSettings(CEnvironmentSettings const &_Other) const -> EEnvironmentSetting
	{
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		if (m_Type != _Other.m_Type)
			ChangedSettings |= EEnvironmentSetting_Type;
		if (m_AgentApplication != _Other.m_AgentApplication)
			ChangedSettings |= EEnvironmentSetting_AgentApplication;
		if (m_ParentApplication != _Other.m_ParentApplication)
			ChangedSettings |= EEnvironmentSetting_ParentApplication;
		if (m_bAutoStart != _Other.m_bAutoStart)
			ChangedSettings |= EEnvironmentSetting_AutoStart;
		// An empty runtime and the explicit platform default are equivalent.
		auto fEffectiveRuntime = [](CStr const &_Runtime) -> CStr
			{
				if (!_Runtime.f_IsEmpty())
					return _Runtime;
#ifdef DPlatformFamily_macOS
				return "AppleContainer";
#else
				return "Docker";
#endif
			}
		;
		if (fEffectiveRuntime(m_ContainerRuntime) != fEffectiveRuntime(_Other.m_ContainerRuntime))
			ChangedSettings |= EEnvironmentSetting_ContainerRuntime;
		if (m_ContainerImage != _Other.m_ContainerImage)
			ChangedSettings |= EEnvironmentSetting_ContainerImage;
		if (m_ContainerNetwork != _Other.m_ContainerNetwork)
			ChangedSettings |= EEnvironmentSetting_ContainerNetwork;
		if (m_ContainerExtraMounts != _Other.m_ContainerExtraMounts)
			ChangedSettings |= EEnvironmentSetting_ContainerExtraMounts;
		if (m_ContainerExtraArguments != _Other.m_ContainerExtraArguments)
			ChangedSettings |= EEnvironmentSetting_ContainerExtraArguments;
		if (m_bContainerReadOnly != _Other.m_bContainerReadOnly)
			ChangedSettings |= EEnvironmentSetting_ContainerReadOnly;
		if (m_OSDependencies != _Other.m_OSDependencies)
			ChangedSettings |= EEnvironmentSetting_OSDependencies;
		if (m_MemoryLimitMB != _Other.m_MemoryLimitMB)
			ChangedSettings |= EEnvironmentSetting_MemoryLimit;
		if (m_CPULimit != _Other.m_CPULimit)
			ChangedSettings |= EEnvironmentSetting_CPULimit;
		if (m_VMImage != _Other.m_VMImage)
			ChangedSettings |= EEnvironmentSetting_VMImage;
		if (m_VMBackend != _Other.m_VMBackend)
			ChangedSettings |= EEnvironmentSetting_VMBackend;
		if (m_VMCPUCount != _Other.m_VMCPUCount)
			ChangedSettings |= EEnvironmentSetting_VMCPUCount;
		if (m_VMMemoryMB != _Other.m_VMMemoryMB)
			ChangedSettings |= EEnvironmentSetting_VMMemoryMB;
		if (m_VMDataDiskGB != _Other.m_VMDataDiskGB)
			ChangedSettings |= EEnvironmentSetting_VMDataDiskGB;

		return ChangedSettings;
	}

	bool CAppManagerActor::CEnvironmentSettings::f_Validate(CStr &o_Error) const
	{
		auto fError = [&](CStr const &_Error)
			{
				o_Error = _Error;
				return false;
			}
		;

		// Streamed enum values may fall outside the supported environment types.
		if (m_Type > CAppManagerInterface::EEnvironmentType_Container)
			return fError("Unknown environment type");

		// Only known runtimes may select the command executable. On macOS, a standalone Docker daemon runs in a VM that cannot reach the host
		// agent socket.
		{
#ifdef DPlatformFamily_macOS
			bool bKnownRuntime = m_ContainerRuntime.f_IsEmpty() || m_ContainerRuntime == "AppleContainer" || m_ContainerRuntime == "Colima";
#else
			bool bKnownRuntime = m_ContainerRuntime.f_IsEmpty() || m_ContainerRuntime == "Docker";
#endif
			if (!bKnownRuntime)
				return fError(fg_Format("'{}' is not a supported container runtime on this host", m_ContainerRuntime));
		}

		if (m_Type == CAppManagerInterface::EEnvironmentType_Container)
		{
			if (m_ContainerImage.f_IsEmpty())
				return fError("For container environments you must specify a container image");
			else if (!m_VMImage.f_IsEmpty())
				return fError("For container environments you cannot specify a VM image");

			bool bAppleContainer = m_ContainerRuntime == "AppleContainer";
#ifdef DPlatformFamily_macOS
			bAppleContainer = bAppleContainer || m_ContainerRuntime.f_IsEmpty();
#endif
			if (bAppleContainer && m_CPULimit.f_Fraction() != 0.0)
				return fError("The Apple container runtime only allocates a whole number of CPUs");

			// Apple container volumes live outside the parent application's directory.
			if (bAppleContainer && !m_ParentApplication.f_IsEmpty())
				return fError("Environments with a parent application need the Colima container runtime on this host");
		}
		else if (m_Type == CAppManagerInterface::EEnvironmentType_VM)
		{
			if (m_VMImage.f_IsEmpty())
				return fError("For VM environments you must specify a VM image");
			else if (!CVersionManager::fs_IsValidApplicationName(m_VMImage))
				return fError(fg_Format("'{}' is not a valid VM image name", m_VMImage));
			else if (!m_ContainerImage.f_IsEmpty())
				return fError("For VM environments you cannot specify a container image");
		}
		else if (m_Type == CAppManagerInterface::EEnvironmentType_Local)
		{
			if (!m_ContainerImage.f_IsEmpty())
				return fError("For local environments you cannot specify a container image");
			else if (!m_VMImage.f_IsEmpty())
				return fError("For local environments you cannot specify a VM image");
		}

		return true;
	}

	// Adds host permissions for settings that cross the environment boundary and application permissions for the agent and parent.
	void CAppManagerActor::CEnvironmentSettings::f_AddPermissionQueries
		(
			NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> &o_Permissions
			, EEnvironmentSetting _ChangedSettings
			, EEnvironmentType _Type
		)
		const
	{
		// Non-default networks can share the host's network or another container's network.
		bool bOtherNetwork = !m_ContainerNetwork.f_IsEmpty() && m_ContainerNetwork != "bridge" && m_ContainerNetwork != "none" && m_ContainerNetwork != "default";

		bool bHostAccess
			= ((_ChangedSettings & EEnvironmentSetting_ContainerExtraMounts) && !m_ContainerExtraMounts.f_IsEmpty())
			|| ((_ChangedSettings & EEnvironmentSetting_ContainerExtraArguments) && !m_ContainerExtraArguments.f_IsEmpty())
			|| ((_ChangedSettings & EEnvironmentSetting_ContainerNetwork) && bOtherNetwork)
			|| ((_ChangedSettings & EEnvironmentSetting_OSDependencies) && !m_OSDependencies.f_IsEmpty() && _Type == CAppManagerInterface::EEnvironmentType_Local)
		;

		if (bHostAccess)
			o_Permissions["HostAccess"] = {CPermissionQuery{"AppManager/EnvironmentHostAccess"}.f_Description("Give environments access to the host in AppManager")};

		auto fAddApplication = [&](CStr const &_Name, EEnvironmentSetting _Setting, CStr const &_Application)
			{
				if (!(_ChangedSettings & _Setting) || _Application.f_IsEmpty())
					return;

				o_Permissions[_Name] = {CPermissionQuery{"AppManager/AppAll", "AppManager/App/{}"_f << _Application}.f_Description("Access application {} in AppManager"_f << _Application)};
			}
		;

		fAddApplication("AgentApplication", EEnvironmentSetting_AgentApplication, m_AgentApplication);
		fAddApplication("ParentApplication", EEnvironmentSetting_ParentApplication, m_ParentApplication);
	}

	void CAppManagerActor::fp_ReadEnvironmentsState()
	{
		if (auto pColima = mp_State.m_StateDatabase.m_Data.f_GetMember("ColimaSettings"))
		{
			if (auto pValue = pColima->f_GetMember("CPUCount", EJsonType_Integer))
				mp_ColimaCPUCount = (uint32)pValue->f_Integer();
			if (auto pValue = pColima->f_GetMember("MemoryMB", EJsonType_Integer))
				mp_ColimaMemoryMB = (uint64)pValue->f_Integer();
			if (auto pValue = pColima->f_GetMember("DiskGB", EJsonType_Integer))
				mp_ColimaDiskGB = (uint64)pValue->f_Integer();
		}

		if (auto pVMSettings = mp_State.m_StateDatabase.m_Data.f_GetMember("VMSettings"))
		{
			if (auto pValue = pVMSettings->f_GetMember("Window", EJsonType_Boolean))
				mp_bVMWindow = pValue->f_Boolean();
		}

		auto pEnvironments = mp_State.m_StateDatabase.m_Data.f_GetMember("Environments");
		if (!pEnvironments)
			return;

		for (auto &EnvironmentEntry : pEnvironments->f_Object())
		{
			CStr const &Name = EnvironmentEntry.f_Name();
			auto &EnvironmentJson = EnvironmentEntry.f_Value();

			auto &Environment = *(mp_Environments[Name] = fg_Construct(Name, this));

			auto &Settings = Environment.m_Settings;

			if (auto pValue = EnvironmentJson.f_GetMember("Type", EJsonType_String))
			{
				if (auto Type = CAppManagerInterface::fs_EnvironmentTypeFromStr(pValue->f_String()))
					Settings.m_Type = *Type;
			}

			if (auto pValue = EnvironmentJson.f_GetMember("AgentApplication", EJsonType_String))
				Settings.m_AgentApplication = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ParentApplication", EJsonType_String))
				Settings.m_ParentApplication = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("AutoStart", EJsonType_Boolean))
				Settings.m_bAutoStart = pValue->f_Boolean();
			if (auto pValue = EnvironmentJson.f_GetMember("StoppedManually", EJsonType_Boolean))
				Environment.m_bStoppedManually = pValue->f_Boolean();
			if (auto pValue = EnvironmentJson.f_GetMember("DataRemovalStarted", EJsonType_Boolean))
				Environment.m_bDataRemovalStarted = pValue->f_Boolean();

			if (auto pValue = EnvironmentJson.f_GetMember("ContainerRuntime", EJsonType_String))
				Settings.m_ContainerRuntime = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerImage", EJsonType_String))
				Settings.m_ContainerImage = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerNetwork", EJsonType_String))
				Settings.m_ContainerNetwork = pValue->f_String();

			if (auto pValue = EnvironmentJson.f_GetMember("ContainerExtraMounts", EJsonType_Object))
			{
				for (auto &Mount : pValue->f_Object())
					Settings.m_ContainerExtraMounts[Mount.f_Name()] = Mount.f_Value().f_String();
			}

			if (auto pValue = EnvironmentJson.f_GetMember("ContainerExtraArguments", EJsonType_Array))
			{
				for (auto &Argument : pValue->f_Array())
					Settings.m_ContainerExtraArguments.f_Insert(Argument.f_String());
			}

			if (auto pValue = EnvironmentJson.f_GetMember("ContainerReadOnly", EJsonType_Boolean))
				Settings.m_bContainerReadOnly = pValue->f_Boolean();

			if (auto pValue = EnvironmentJson.f_GetMember("OSDependencies", EJsonType_Array))
			{
				for (auto &Package : pValue->f_Array())
					Settings.m_OSDependencies.f_Insert(Package.f_String());
			}

			if (auto pValue = EnvironmentJson.f_GetMember("MemoryLimitMB", EJsonType_Integer))
				Settings.m_MemoryLimitMB = (uint64)pValue->f_Integer();
			{
				auto pValue = EnvironmentJson.f_GetMember("CPULimit", EJsonType_Float);
				if (!pValue)
					pValue = EnvironmentJson.f_GetMember("CPULimit", EJsonType_Integer);
				if (pValue)
					Settings.m_CPULimit = pValue->f_AsFloat();
			}

			if (auto pValue = EnvironmentJson.f_GetMember("VMImage", EJsonType_String))
				Settings.m_VMImage = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMBackend", EJsonType_String))
				Settings.m_VMBackend = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMCPUCount", EJsonType_Integer))
				Settings.m_VMCPUCount = (uint32)pValue->f_Integer();
			if (auto pValue = EnvironmentJson.f_GetMember("VMMemoryMB", EJsonType_Integer))
				Settings.m_VMMemoryMB = (uint64)pValue->f_Integer();
			if (auto pValue = EnvironmentJson.f_GetMember("VMDataDiskGB", EJsonType_Integer))
				Settings.m_VMDataDiskGB = (uint64)pValue->f_Integer();

			if (auto pValue = EnvironmentJson.f_GetMember("ContainerFingerprint", EJsonType_String))
				Environment.m_ContainerFingerprint = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerLaunchID", EJsonType_String))
				Environment.m_ContainerLaunchID = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerRequestTicketMagic", EJsonType_String))
				Environment.m_ContainerRequestTicketMagic = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerMounts", EJsonType_Array))
			{
				for (auto &Mount : pValue->f_Array())
					Environment.m_ContainerMounts.f_Insert(fg_TempCopy(Mount.f_String()));
			}
			if (auto pValue = EnvironmentJson.f_GetMember("ListenPort", EJsonType_Integer))
				Environment.m_ListenPort = (uint32)pValue->f_Integer();
			if (auto pValue = EnvironmentJson.f_GetMember("VMMACAddress", EJsonType_String))
				Environment.m_VMMACAddress = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMAgentLaunchID", EJsonType_String))
				Environment.m_VMAgentLaunchID = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMAgentFingerprint", EJsonType_String))
				Environment.m_VMAgentFingerprint = pValue->f_String();

			// A surviving container can reconnect only with its creation-time launch ID.
			Environment.m_LaunchID = Environment.m_ContainerLaunchID;

			// A surviving VM agent can reconnect only with the launch ID from its guest installation.
			if (Environment.m_LaunchID.f_IsEmpty())
				Environment.m_LaunchID = Environment.m_VMAgentLaunchID;
		}
	}

	TCFuture<void> CAppManagerActor::fp_UpdateEnvironmentJson(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto &Environment = *_pEnvironment;
		if (Environment.m_bDeleted)
			co_return DMibErrorInstance("Environment has been deleted");

		auto &Settings = Environment.m_Settings;

		auto &EnvironmentJson = mp_State.m_StateDatabase.m_Data["Environments"][Environment.m_Name];
		EnvironmentJson["Type"] = CAppManagerInterface::fs_EnvironmentTypeToStr(Settings.m_Type);
		EnvironmentJson["AgentApplication"] = Settings.m_AgentApplication;
		EnvironmentJson["ParentApplication"] = Settings.m_ParentApplication;
		EnvironmentJson["AutoStart"] = Settings.m_bAutoStart;
		EnvironmentJson["StoppedManually"] = Environment.m_bStoppedManually;
		EnvironmentJson["DataRemovalStarted"] = Environment.m_bDataRemovalStarted;

		EnvironmentJson["ContainerRuntime"] = Settings.m_ContainerRuntime;
		EnvironmentJson["ContainerImage"] = Settings.m_ContainerImage;
		EnvironmentJson["ContainerNetwork"] = Settings.m_ContainerNetwork;
		{
			auto &Mounts = EnvironmentJson["ContainerExtraMounts"] = CEJsonSortedYaml();
			Mounts.f_Object();
			for (auto &Mount : Settings.m_ContainerExtraMounts)
				Mounts[Settings.m_ContainerExtraMounts.fs_GetKey(Mount)] = Mount;
		}
		{
			auto &Arguments = EnvironmentJson["ContainerExtraArguments"].f_Array();
			Arguments.f_Clear();
			for (auto &Argument : Settings.m_ContainerExtraArguments)
				Arguments.f_Insert(Argument);
		}

		EnvironmentJson["ContainerReadOnly"] = Settings.m_bContainerReadOnly;
		{
			auto &DependenciesJson = EnvironmentJson["OSDependencies"].f_Array();
			DependenciesJson.f_Clear();
			for (auto &Package : Settings.m_OSDependencies)
				DependenciesJson.f_Insert(Package);
		}
		EnvironmentJson["MemoryLimitMB"] = Settings.m_MemoryLimitMB;
		EnvironmentJson["CPULimit"] = Settings.m_CPULimit;

		EnvironmentJson["VMImage"] = Settings.m_VMImage;
		EnvironmentJson["VMBackend"] = Settings.m_VMBackend;
		EnvironmentJson["VMCPUCount"] = Settings.m_VMCPUCount;
		EnvironmentJson["VMMemoryMB"] = Settings.m_VMMemoryMB;
		EnvironmentJson["VMDataDiskGB"] = Settings.m_VMDataDiskGB;

		EnvironmentJson["ContainerFingerprint"] = Environment.m_ContainerFingerprint;
		EnvironmentJson["ContainerLaunchID"] = Environment.m_ContainerLaunchID;
		EnvironmentJson["ContainerRequestTicketMagic"] = Environment.m_ContainerRequestTicketMagic;
		{
			auto &MountsJson = EnvironmentJson["ContainerMounts"].f_Array();
			MountsJson.f_Clear();
			for (auto &Mount : Environment.m_ContainerMounts)
				MountsJson.f_Insert(Mount);
		}
		EnvironmentJson["ListenPort"] = Environment.m_ListenPort;
		EnvironmentJson["VMMACAddress"] = Environment.m_VMMACAddress;
		EnvironmentJson["VMAgentLaunchID"] = Environment.m_VMAgentLaunchID;
		EnvironmentJson["VMAgentFingerprint"] = Environment.m_VMAgentFingerprint;

		co_return co_await mp_State.m_StateDatabase.f_Save();
	}

	TCFuture<void> CAppManagerActor::fp_SetEnvironmentStoppedManually(TCSharedPointer<CEnvironment> _pEnvironment, bool _bStoppedManually)
	{
		if (_pEnvironment->m_bStoppedManually == _bStoppedManually)
			co_return {};

		_pEnvironment->m_bStoppedManually = _bStoppedManually;

		// Automatic updates skip the applications of a manually stopped environment without rescheduling, so the dependency pass that ends the
		// start or restart that clears the mark checks them
		if (!_bStoppedManually)
			mp_bPendingAutoUpdate = true;

		co_return co_await fp_UpdateEnvironmentJson(_pEnvironment);
	}

	CAppManagerInterface::CEnvironmentInfo CAppManagerActor::fp_GetEnvironmentInfo(CEnvironment const &_Environment)
	{
		auto &Settings = _Environment.m_Settings;

		CAppManagerInterface::CEnvironmentInfo OutEnvironment;

		OutEnvironment.m_Status = _Environment.m_Status;
		OutEnvironment.m_StatusSeverity = _Environment.m_StatusSeverity;
		OutEnvironment.m_HostID = _Environment.m_AgentHostID;

		// Configuration failure leaves the agent running. Launches and scripts retry configuration and fail if it still fails.
		if
		(
			_Environment.m_AgentInterface
			&& !_Environment.m_AgentConfigurationError.f_IsEmpty()
			&& !_Environment.m_nPendingAgentConfigurations
			&& OutEnvironment.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_None
		)
		{
			OutEnvironment.m_Status = "{}, configuration failed: {}"_f << _Environment.m_Status << _Environment.m_AgentConfigurationError;
			OutEnvironment.m_StatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;
		}

		OutEnvironment.m_Type = Settings.m_Type;
		OutEnvironment.m_AgentApplication = Settings.m_AgentApplication;
		OutEnvironment.m_ParentApplication = Settings.m_ParentApplication;
		OutEnvironment.m_bAutoStart = Settings.m_bAutoStart;

		OutEnvironment.m_ContainerRuntime = Settings.m_ContainerRuntime;
		OutEnvironment.m_ContainerImage = Settings.m_ContainerImage;
		OutEnvironment.m_ContainerNetwork = Settings.m_ContainerNetwork;
		OutEnvironment.m_ContainerExtraMounts = Settings.m_ContainerExtraMounts;
		OutEnvironment.m_ContainerExtraArguments = Settings.m_ContainerExtraArguments;
		OutEnvironment.m_bContainerReadOnly = Settings.m_bContainerReadOnly;

		OutEnvironment.m_MemoryLimitMB = Settings.m_MemoryLimitMB;
		OutEnvironment.m_CPULimit = Settings.m_CPULimit;

		OutEnvironment.m_VMImage = Settings.m_VMImage;
		OutEnvironment.m_VMBackend = Settings.m_VMBackend;
		OutEnvironment.m_VMCPUCount = Settings.m_VMCPUCount;
		OutEnvironment.m_VMMemoryMB = Settings.m_VMMemoryMB;
		OutEnvironment.m_VMDataDiskGB = Settings.m_VMDataDiskGB;

		OutEnvironment.m_OSDependencies = Settings.m_OSDependencies;

		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment == _Environment.m_Name)
				OutEnvironment.m_Applications[pApplication->m_Name];
		}

		return OutEnvironment;
	}

	TCFuture<void> CAppManagerActor::fp_RegisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto Permissions = fg_CreateSet<CStr>(fg_Format("AppManager/Environment/{}", _pEnvironment->m_Name));
		co_return co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RegisterPermissions, fg_Move(Permissions));
	}

	TCFuture<void> CAppManagerActor::fp_UnregisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto Permissions = fg_CreateSet<CStr>(fg_Format("AppManager/Environment/{}", _pEnvironment->m_Name));
		co_return co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_UnregisterPermissions, fg_Move(Permissions));
	}

	auto CAppManagerActor::fp_AddEnvironment
		(
			CStr _Name
			, CEnvironmentSettings _Settings
			, EEnvironmentSetting _ChangedSettings
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CCallingHostInfo _CallingHostInfo
		)
		-> TCFuture<void>
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentAdd"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;
		_Settings.f_AddPermissionQueries(Permissions, _ChangedSettings, _Settings.m_Type);

		// The dependency pass starts an automatically started environment, so adding one needs the permission to start the environment
		bool bAutoStart = (_ChangedSettings & EEnvironmentSetting_AutoStart) ? _Settings.m_bAutoStart : CEnvironmentSettings().m_bAutoStart;
		if (bAutoStart)
			Permissions["Start"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Add environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied adding environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment add, command)", Permissions["Command"]);

		if (bAutoStart && !HasPermissions["Start"])
			co_return Auditor.f_AccessDenied("(Environment add, automatic start)", Permissions["Start"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment add, environment name)", Permissions["Environment"]);

		for (auto *pName : {"HostAccess", "AgentApplication", "ParentApplication"})
		{
			if (auto *pHasPermission = HasPermissions.f_FindEqual(pName); pHasPermission && !*pHasPermission)
				co_return Auditor.f_AccessDenied("(Environment add, {})"_f << pName, Permissions[pName]);
		}

		if (!CVersionManager::fs_IsValidApplicationName(_Name))
			co_return Auditor.f_Exception(fg_Format("'{}' is not a valid environment name", _Name));

		CEnvironmentSettings NewSettings;
		NewSettings.f_ApplySettings(_ChangedSettings, _Settings);

		// Adding an environment can change the shared Colima VM's mounts and restart the environments already running in it. Check restart
		// permissions for those environments. An environment that starts while access is checked wasn't checked, so the add is refused then.
		// One that starts after the environment was added is restarted by the start of the added environment, as by any later start or pull,
		// which can restart environments its caller has no access to anyway. Only the audit names an environment that wasn't checked.
		if (fsp_SettingsUseOwnColimaSystem(NewSettings))
		{
			auto CheckedNames = fp_RunningColimaEnvironmentNames(_Name);

			co_await fp_CheckEnvironmentRestartAccess(CheckedNames, "Restart environments to share the directories of a colima environment in AppManager", _CallingHostInfo);

			for (auto &RunningName : fp_RunningColimaEnvironmentNames(_Name))
			{
				if (CheckedNames.f_Contains(RunningName) < 0)
				{
					Auditor.f_Error(fg_Format("Colima environment '{}' started while access was checked", RunningName));
					co_return DMibErrorInstance("A Colima environment started while access was checked. Add the environment again.");
				}
			}
		}

		if (mp_Environments.f_FindEqual(_Name))
			co_return Auditor.f_Exception(fg_Format("Environment '{}' already exists", _Name));

		// Environment names become paths on a potentially case-insensitive filesystem.
		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Name.f_CmpNoCase(_Name) == 0)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' differs from environment '{}' only in case", _Name, pEnvironment->m_Name));
		}

		// The listen and permissions are keyed by environment name. Reserve the name while the removal call is in progress so a new environment
		// cannot claim it while cleanup is being initiated.
		for (auto &RemovingName : mp_RemovingEnvironmentNames)
		{
			if (RemovingName.f_CmpNoCase(_Name) == 0)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is still being removed", RemovingName));
		}

		if (NewSettings.m_AgentApplication.f_IsEmpty() && NewSettings.m_Type != CAppManagerInterface::EEnvironmentType_Local)
			NewSettings.m_AgentApplication = "SelfUpdate.{}"_f << fsp_GetEnvironmentGuestPlatform(NewSettings.m_Type);

		{
			CStr Error;
			if (!NewSettings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		if (!NewSettings.m_ParentApplication.f_IsEmpty() && !mp_Applications.f_FindEqual(NewSettings.m_ParentApplication))
			co_return Auditor.f_Exception(fg_Format("Parent application '{}' does not exist", NewSettings.m_ParentApplication));

		if (CStr Error = fp_CheckLocalEnvironmentAccounts(NewSettings); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (auto *pParent = mp_Applications.f_FindEqual(NewSettings.m_ParentApplication); pParent && fp_ApplicationRemoteStorageEnvironment(**pParent))
			co_return Auditor.f_Exception(fg_Format("Parent application '{}' keeps its files in environment-managed storage", NewSettings.m_ParentApplication));

		if (CStr Sharing = fp_FindEnvironmentSharingVMImage(_Name, NewSettings); !Sharing.f_IsEmpty())
			co_return Auditor.f_Exception(fg_Format("VM image '{}' is used by environment '{}'", NewSettings.m_VMImage, Sharing));

		auto pEnvironment = mp_Environments[_Name] = fg_Construct(_Name, this);
		pEnvironment->m_Settings = NewSettings;

		co_await (fp_RegisterEnvironmentPermissions(pEnvironment) % "Failed to register environment permissions" % Auditor);

		_fOnInfo("Saving environment state");
		co_await (fp_UpdateEnvironmentJson(pEnvironment) % "Failed to save environment state" % Auditor);

		// The dependency pass starts an environment that starts automatically, and launches the applications waiting for the environment
		if (!mp_bStoppingApp)
			fp_UpdateApplicationDependencies();

		_fOnInfo(fg_Format("Environment '{}' was successfully added", _Name));
		Auditor.f_Info(fg_Format("Added environment '{}'", _Name));

		co_return {};
	}

	// Removal keeps the storage unless _bDeleteApplicationData is set. Adding an environment with the same name reuses retained storage.
	auto CAppManagerActor::fp_RemoveEnvironment(CStr _Name, bool _bDeleteApplicationData, TCFunction<void (CStr const &_Info)> _fOnInfo, CCallingHostInfo _CallingHostInfo) -> TCFuture<void>
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentRemove"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Remove environment from AppManager", Permissions, _CallingHostInfo) % "Permission denied removing environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment remove, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment remove, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		// Like adding one, removing a Colima environment changes the shared Colima VM's mounts, and the next start restarts the environments
		// running in it to drop its directories. The check covers the environments running now: one that starts while access is checked is
		// restarted by a later start or pull, which can restart environments its caller has no access to anyway.
		if (fp_UseOwnColimaSystem(*pFindEnvironment))
		{
			auto pCheckedEnvironment = *pFindEnvironment;

			co_await fp_CheckEnvironmentRestartAccess
				(
					fp_RunningColimaEnvironmentNames(_Name)
					, "Restart environments to stop sharing the directories of a colima environment in AppManager"
					, _CallingHostInfo
				)
			;

			// The environment can be removed and added again under its name while access is checked.
			pFindEnvironment = mp_Environments.f_FindEqual(_Name);
			if (!pFindEnvironment || *pFindEnvironment != pCheckedEnvironment)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed while access was checked", _Name));
		}

		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment == _Name)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is used by application '{}'. Change the application settings first.", _Name, pApplication->m_Name));
		}

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_bRemoving)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' is already being removed", _Name));

		// A container replacement removes by name and could delete the container of a re-added environment.
		if (pEnvironment->m_bReplacingContainerAfterPull)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' is being replaced after a pull", _Name));

		// An add counts in the host stagings from its download on, before it is a pending install.
		if (pEnvironment->m_nPendingInstalls || pEnvironment->m_nHostStagings)
			co_return Auditor.f_Exception(fg_Format("Applications are being installed in environment '{}'", _Name));

		// The VM window client reserves the image bundle until it closes.
		if (pEnvironment->m_bWindowOpen)
			co_return Auditor.f_Exception(fg_Format("Close the window of environment '{}' before removing it", _Name));

		// The guard against starts goes with the environment, so only a removal that finishes the deletion removes it. A container runtime can go
		// on deleting a named volume after shutdown ended the command that removes it.
		if (pEnvironment->m_bDataRemovalStarted && !_bDeleteApplicationData)
			co_return Auditor.f_Exception(fg_Format("A removal of environment '{}' deleted part of its data. Remove it again with --delete-application-data.", _Name));

		pEnvironment->m_bRemoving = true;
		auto ClearRemoving = g_OnScopeExit / [pEnvironment]
			{
				pEnvironment->m_bRemoving = false;
			}
		;

		// Even an environment with no applications may be installing OS packages. Stopping then can leave the guest or Local host packages
		// broken. Both idle waits share one guest deadline, which closes the file applies from that time also between the waits and during the
		// stop.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment operations" % Auditor);

		// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through the
		// actor queue, where an update can be admitted first, so wait again with admission closed.
		++pEnvironment->m_nUpdateAdmissionClosed;
		auto ReopenUpdateAdmission = g_OnScopeExit / [pEnvironment]
			{
				--pEnvironment->m_nUpdateAdmissionClosed;
			}
		;

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment operations" % Auditor);

		bool bContainer = pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container;

		// Closed parent encryption hides the environment storage.
		if (_bDeleteApplicationData)
		{
			CStr StorageError;
			CAppManagerInterface::EStatusSeverity StorageSeverity;
			if (!fp_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
				co_return Auditor.f_Exception(fg_Format("Cannot delete the data of environment '{}': {}", _Name, StorageError));
		}

		// The stop doesn't wait for a managed runtime that is still starting after a host restart. A removal that an administrator runs while
		// the runtime starts can fail to stop the container, and then fails with that error and can be run again.
		co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);

		// The managed runtime can still be stopped when removal runs after a host restart. Removing a recorded container or deleting environment data
		// requires the runtime, so removal can start it. The use of a Colima VM is taken after the stop, which can wait for a start that waits for
		// a restart of the VM.
		COnScopeExitShared ContainerSystemUse;
		if (bContainer && (!pEnvironment->m_ContainerFingerprint.f_IsEmpty() || _bDeleteApplicationData || pEnvironment->m_bDataRemovalStarted))
			ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment) % "Failed to start the container system" % Auditor);

		if (bContainer)
			co_await fp_RemoveEnvironmentContainer(pEnvironment);

		// Delete the stored data after stopping the container or VM so guest processes cannot change files during deletion. A deletion that
		// fails or that shutdown ends can leave part of the data, and the cleanup container of a container runtime can still delete it, so the
		// environment refuses to start until a removal finishes. Each deleting step records that guard right before it begins
		// (fp_RunEnvironmentDataDeletion), so a removal that fails before then, as when Colima can't unmount the data image, leaves the
		// environment startable with its data, and a step that shutdown keeps from beginning drops a guard it set. The guard of an earlier removal
		// stays. The runtime can go on deleting after shutdown ends its command, so a container data deletion counts as begun once its command is
		// run.
		if (_bDeleteApplicationData)
		{
			auto fStopping = [this]
				{
					return mp_bStoppingApp || mp_State.m_bStoppingApp;
				}
			;

			if (bContainer && fp_UseOwnColimaSystem(pEnvironment) && !fStopping())
				co_await (fp_ForgetColimaShares() % Auditor);

			if (bContainer && !fStopping())
				co_await (fp_RemoveEnvironmentDataVolume(pEnvironment) % Auditor);

			bool bStorageDeleted = co_await
				(
					fp_RunEnvironmentDataDeletion
					(
						pEnvironment
						, [this, pEnvironment]
						{
							return fp_DeleteEnvironmentStorage(pEnvironment);
						}
					)
					% Auditor
				)
			;

			// Only shutdown or a destroy refuses or ends the deletion, so outside them a deletion that deleted nothing found no storage, and the
			// removal goes on without a guard of its own
			if (!bStorageDeleted && (fStopping() || mp_bLaunchesEndedAtShutdown))
			{
				if (pEnvironment->m_bDataRemovalStarted)
				{
					co_return Auditor.f_Exception
						(
							fg_Format
							(
								"The AppManager is stopping, so the application data of environment '{}' can be partly deleted. Remove the environment"
								" again with --delete-application-data to finish deleting it."
								, _Name
							)
						)
					;
				}

				co_return Auditor.f_Exception(fg_Format("The AppManager is stopping, so the application data of environment '{}' is kept", _Name));
			}
		}
		else if (fp_EnvironmentUsesRemoteStorage(*pEnvironment))
			_fOnInfo("Kept the application data of environment '{}'. To delete it, remove the environment with --delete-application-data."_f << _Name);

		// The guard against starts goes with the environment, and an environment added again under the name uses the same data directory, so a
		// cleanup container that a removal ended at shutdown left deleting the data is removed first
		if (bContainer && pEnvironment->m_bDataRemovalStarted)
			co_await (fp_RemoveContainerNamed(pEnvironment, fp_GetDataDeleteContainerName(pEnvironment)) % "Failed to remove the container deleting the data" % Auditor);

		pEnvironment->m_bDeleted = true;
		mp_Environments.f_Remove(_Name);

		mp_RemovingEnvironmentNames[_Name];
		auto EndNameRemoval = g_OnScopeExit / [this, _Name]
			{
				mp_RemovingEnvironmentNames.f_Remove(_Name);
			}
		;

		if (auto *pEnvironmentsState = mp_State.m_StateDatabase.m_Data.f_GetMember("Environments"))
		{
			if (pEnvironmentsState->f_GetMember(_Name))
				pEnvironmentsState->f_RemoveMember(_Name);
		}

		co_await (mp_State.m_StateDatabase.f_Save() % "Failed to save state" % Auditor);

		// The trust manager persists listens separately from environment state.
		co_await fp_RemoveEnvironmentListen(pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to remove environment listen");

		fp_UnregisterEnvironmentPermissions(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to unregister environment permissions");

		_fOnInfo(fg_Format("Environment '{}' was successfully removed", _Name));
		Auditor.f_Info(fg_Format("Removed environment '{}'", _Name));

		co_return {};
	}

	auto CAppManagerActor::fp_ChangeEnvironmentSettings
		(
			CStr _Name
			, CEnvironmentSettings _Settings
			, EEnvironmentSetting _ChangedSettings
			, TCFunction<void (CStr const &_Info)> _fOnInfo
			, CCallingHostInfo _CallingHostInfo
		)
		-> TCFuture<void>
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentChangeSettings"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;
		// The same name can be re-added with another type during the permission check. Validate the type authorized by that check.
		CAppManagerInterface::EEnvironmentType QueriedType = _Settings.m_Type;
		bool bQueriedAutoStart = false;
		if (auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name))
		{
			QueriedType = (*pFindEnvironment)->m_Settings.m_Type;
			bQueriedAutoStart = (*pFindEnvironment)->m_Settings.m_bAutoStart;
		}

		_Settings.f_AddPermissionQueries(Permissions, _ChangedSettings, QueriedType);

		// The dependency pass starts an automatically started environment that doesn't run, also right after this change, so enabling it
		// needs the permission to start the environment. Repeating an enabled automatic start doesn't enable it.
		bool bRequestsAutoStart = (_ChangedSettings & EEnvironmentSetting_AutoStart) && _Settings.m_bAutoStart;
		bool bEnablesAutoStart = bRequestsAutoStart && !bQueriedAutoStart;
		if (bEnablesAutoStart)
			Permissions["Start"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Change environment settings in AppManager", Permissions, _CallingHostInfo) % "Permission denied changing environment settings" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment change settings, command)", Permissions["Command"]);

		if (bEnablesAutoStart && !HasPermissions["Start"])
			co_return Auditor.f_AccessDenied("(Environment change settings, automatic start)", Permissions["Start"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment change settings, environment name)", Permissions["Environment"]);

		for (auto *pName : {"HostAccess", "AgentApplication", "ParentApplication"})
		{
			if (auto *pHasPermission = HasPermissions.f_FindEqual(pName); pHasPermission && !*pHasPermission)
				co_return Auditor.f_AccessDenied("(Environment change settings, {})"_f << pName, Permissions[pName]);
		}

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_Settings.m_Type != QueriedType)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was replaced while its settings changed", _Name));

		// The permission check didn't cover enabling an automatic start that was disabled while it ran
		if (bRequestsAutoStart && !bEnablesAutoStart && !pEnvironment->m_Settings.m_bAutoStart)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed while its settings changed", _Name));

		auto OldSettings = pEnvironment->m_Settings;
		auto NewSettings = OldSettings;
		NewSettings.f_ApplySettings(_ChangedSettings, _Settings);

		if (NewSettings.m_AgentApplication.f_IsEmpty() && NewSettings.m_Type != CAppManagerInterface::EEnvironmentType_Local)
			NewSettings.m_AgentApplication = "SelfUpdate.{}"_f << fsp_GetEnvironmentGuestPlatform(NewSettings.m_Type);

		{
			CStr Error;
			if (!NewSettings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		EEnvironmentSetting ChangedSettings = pEnvironment->m_Settings.f_ChangedSettings(NewSettings);

		if (ChangedSettings == EEnvironmentSetting_None)
		{
			_fOnInfo("No settings were changed");
			co_return {};
		}

		// Extra mounts, the parent application and the runtime can change the shared Colima VM's mounts and require restarting other
		// environments on that VM.
		EEnvironmentSetting ColimaShareSettings = EEnvironmentSetting_ContainerExtraMounts | EEnvironmentSetting_ParentApplication | EEnvironmentSetting_ContainerRuntime;
		bool bColimaShareChange = (ChangedSettings & ColimaShareSettings) && (fsp_SettingsUseOwnColimaSystem(OldSettings) || fsp_SettingsUseOwnColimaSystem(NewSettings));
		TCVector<CStr> CheckedColimaNames;
		if (bColimaShareChange)
		{
			CheckedColimaNames = fp_RunningColimaEnvironmentNames(_Name);
			co_await fp_CheckEnvironmentRestartAccess(CheckedColimaNames, "Restart environments to change the colima shares in AppManager", _CallingHostInfo);

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its settings changed", _Name));
		}

		// Only the runtime that created the data volume can use or remove it.
		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && !(pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping))
		{
			bool bDataVolumeExists = co_await (fp_EnvironmentDataVolumeExists(pEnvironment) % "Failed to check the data volume of the current container runtime" % Auditor);

			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its container runtime changed", _Name));

			if (bDataVolumeExists)
			{
				co_return Auditor.f_Exception
					(
						fg_Format
						(
							"The data volume of environment '{}' exists in the current container runtime. Remove the environment with --delete-application-data "
							"and add it again to change its container runtime."
							, _Name
						)
					)
				;
			}
		}

		if (ChangedSettings & (EEnvironmentSetting_ParentApplication | EEnvironmentSetting_AgentApplication))
		{
			if (CStr Error = fp_CheckLocalEnvironmentAccounts(NewSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		if (ChangedSettings & EEnvironmentSetting_ParentApplication)
		{
			// Closed encryption would hide existing storage from the check.
			auto fStorageUnavailableError = [&]() -> CStr
				{
					CStr StorageError;
					CAppManagerInterface::EStatusSeverity StorageSeverity;
					if (!fp_EnvironmentStorageReady(*pEnvironment, StorageError, StorageSeverity))
						return "The parent application cannot change while the environment storage is unavailable: {}"_f << StorageError;

					return {};
				}
			;

			if (CStr Error = fStorageUnavailableError(); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			// The stagings of adds and updates write under the storage directory of the current parent, which the close of its encryption no
			// longer covers once the parent changed. Checked again after the storage check, since a staging can start while it suspends.
			auto fStagingError = [&]() -> CStr
				{
					if (pEnvironment->m_nPendingInstalls || pEnvironment->m_nHostStagings)
						return fg_Format("Applications are being installed in environment '{}'", _Name);

					for (auto &pAdding : mp_AddingApplicationsInStorage)
					{
						if (pAdding->m_Settings.m_LaunchEnvironment == _Name)
							return fg_Format("Application '{}' is being added to environment '{}'", pAdding->m_Name, _Name);
					}

					return {};
				}
			;

			if (CStr Error = fStagingError(); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				co_return Auditor.f_Exception("Stop the environment before changing the parent application, because it moves the environment storage");

			// Changing the parent does not move storage, so this would strand existing files.
			CStr StorageDirectory = fp_GetEnvironmentStorageDirectory(*pEnvironment);
			bool bHasStorage;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				bHasStorage = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [StorageDirectory]()
						{
							return CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory);
						}
					)
				;
			}

			// Environment state and parent entries can change during the storage check. Revalidate them after it.
			if (pEnvironment->m_bDeleted || pEnvironment->m_bRemoving || pEnvironment->m_Settings.f_ChangedSettings(OldSettings) != EEnvironmentSetting_None)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was changed or removed while its parent application changed", _Name));

			if (bHasStorage)
				co_return Auditor.f_Exception(fg_Format("The environment storage at '{}' exists. Remove and add the environment to change its parent application.", StorageDirectory));

			if (CStr Error = fStorageUnavailableError(); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			if (CStr Error = fStagingError(); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			if (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				co_return Auditor.f_Exception("Stop the environment before changing the parent application, because it moves the environment storage");

			if (!NewSettings.m_ParentApplication.f_IsEmpty() && !mp_Applications.f_FindEqual(NewSettings.m_ParentApplication))
				co_return Auditor.f_Exception(fg_Format("Parent application '{}' does not exist", NewSettings.m_ParentApplication));

			if (auto *pParent = mp_Applications.f_FindEqual(NewSettings.m_ParentApplication); pParent && fp_ApplicationRemoteStorageEnvironment(**pParent))
				co_return Auditor.f_Exception(fg_Format("Parent application '{}' keeps its files in environment-managed storage", NewSettings.m_ParentApplication));
		}

		if ((ChangedSettings & (EEnvironmentSetting_VMImage | EEnvironmentSetting_ParentApplication)))
		{
			if (CStr Sharing = fp_FindEnvironmentSharingVMImage(_Name, NewSettings); !Sharing.f_IsEmpty())
				co_return Auditor.f_Exception(fg_Format("VM image '{}' is used by environment '{}'", NewSettings.m_VMImage, Sharing));
		}

		// The VM bundle is under the parent application, so changing the parent can select a different bundle just like changing the image.
		EEnvironmentSetting VMBundleSettings = EEnvironmentSetting_VMImage;
		if (NewSettings.m_Type == CAppManagerInterface::EEnvironmentType_VM)
			VMBundleSettings |= EEnvironmentSetting_ParentApplication;

		// Reject bundle changes until the VM stops using its bundle. The image sharing check can see only the configured bundle.
		if
		(
			(ChangedSettings & VMBundleSettings)
			&& (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping || pEnvironment->m_bWindowOpen || pEnvironment->m_VMActor)
		)
		{
			co_return Auditor.f_Exception("Stop the environment before changing its VM image or parent application");
		}

		// Changing the type would abandon the installed files and leave no way to stop or remove the old environment.
		if (ChangedSettings & EEnvironmentSetting_Type)
			co_return Auditor.f_Exception("Remove and add the environment to change its type");

		// Keep the runtime unchanged while the container is active so the stop reaches the runtime that started it.
		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping))
			co_return Auditor.f_Exception("Stop the environment before changing the container runtime");

		// The replacement after a pull removes the container from the runtime that the image was pulled into
		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && pEnvironment->m_bReplacingContainerAfterPull)
			co_return Auditor.f_Exception("The container of the environment is being replaced after a pull. Change the container runtime when it is.");

		// A recorded creation can belong to a stopped container. Keep its runtime because only that runtime can remove it.
		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && !pEnvironment->m_ContainerFingerprint.f_IsEmpty())
			co_return Auditor.f_Exception("The container of the environment exists. Remove and add the environment to change its container runtime.");

		// A new runtime cannot see the previous runtime's application storage.
		if ((ChangedSettings & EEnvironmentSetting_ContainerRuntime) && fp_EnvironmentUsesRemoteStorage(*pEnvironment))
		{
			for (auto &pApplication : mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment == _Name)
				{
					co_return Auditor.f_Exception
						(
							fg_Format("Application '{}' keeps its files in the storage of the container runtime. Change the application settings first.", pApplication->m_Name)
						)
					;
				}
			}
		}

		// An environment that started while access was checked wasn't checked, so the change is refused then, as by --environment-add, and only
		// the audit names it
		if (bColimaShareChange)
		{
			for (auto &RunningName : fp_RunningColimaEnvironmentNames(_Name))
			{
				if (CheckedColimaNames.f_Contains(RunningName) < 0)
				{
					Auditor.f_Error(fg_Format("Colima environment '{}' started while access was checked", RunningName));
					co_return DMibErrorInstance("A Colima environment started while access was checked. Change the settings again.");
				}
			}
		}

		pEnvironment->m_Settings = NewSettings;

		// The old guest installation retains this environment's launch ID and could use it to register here when its image boots for another
		// environment.
		if (ChangedSettings & VMBundleSettings)
		{
			pEnvironment->m_LaunchID = {};
			pEnvironment->m_VMAgentLaunchID = {};
			pEnvironment->m_VMAgentFingerprint = {};
		}

		// Queue configuration before saving settings so launches and scripts that start during the save wait for the required packages. Send the
		// configuration even if the save fails because repeating the change sees the same settings in memory.
		if ((ChangedSettings & EEnvironmentSetting_OSDependencies) && pEnvironment->f_IsStarted())
		{
			_fOnInfo("Configuring the running environment agent with the changed OS dependencies");
			fp_SendEnvironmentAgentConfig(*pEnvironment);
		}

		_fOnInfo("Saving environment state");
		auto SaveResult = co_await fp_UpdateEnvironmentJson(pEnvironment).f_Wrap();

		if (!SaveResult)
			co_return Auditor.f_Exception(fg_Format("Failed to save environment state: {}", SaveResult.f_GetExceptionStr()));

		_fOnInfo("Environment settings were successfully changed");
		Auditor.f_Info(fg_Format("Updated settings for environment '{}'", _Name));

		// Changed settings, like a removed extra mount, can be what applications waiting to launch in the environment need.
		if (!mp_bStoppingApp)
			fp_UpdateApplicationDependencies();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStart"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Start environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied starting environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment start, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment start, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		// Shutdown refuses the start, which must then neither supersede an --environment-stop that waits nor clear its mark, or the environment
		// would start again with the next AppManager.
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		// Shutdown can also begin during the save or the start, and then refuses or ends the start, which keeps the mark the same way. The latest
		// of overlapping explicit starts restores it, so a start that overlaps one that cleared the mark keeps that mark too, unless an explicit
		// start succeeded since it began.
		bool bWasStoppedManually = pEnvironment->f_BeginStartKeepingStopMark();
		umint nExplicitStarts = pEnvironment->f_CountExplicitStart();
		umint nSucceededExplicitStarts = pEnvironment->m_nSucceededExplicitStarts;

		auto EndKeepingStopMark = g_OnScopeExit / [pEnvironment, bWasStoppedManually]
			{
				if (bWasStoppedManually)
					--pEnvironment->m_nStartsKeepingStopMark;
			}
		;

		auto KeepStopMarkAtShutdown = co_await fg_AsyncDestroyLogError
			(
				[this, pEnvironment, bWasStoppedManually, nExplicitStarts, nSucceededExplicitStarts]() -> TCFuture<void>
				{
					if
					(
						!bWasStoppedManually
						|| pEnvironment->m_nExplicitStarts != nExplicitStarts
						|| pEnvironment->m_nSucceededExplicitStarts != nSucceededExplicitStarts
						|| !(mp_bStoppingApp || mp_State.m_bStoppingApp)
					)
					{
						return g_Void;
					}

					return (fp_SetEnvironmentStoppedManually(pEnvironment, true) % ("Failed to keep environment '{}' stopped manually"_f << pEnvironment->m_Name)).f_Dispatch();
				}
			)
		;

		co_await (fp_SetEnvironmentStoppedManually(pEnvironment, false) % "Failed to save environment state" % Auditor);

		// Applications wait while the environment is stopped manually. Once that is cleared, give them a retry even when the start fails, since
		// their launch can be what makes the environment's storage ready. The command reports the result of its own start: when the storage is
		// closed, it fails, and the launch of the application that opens the storage starts the environment afterwards. A start that fails before
		// its agent launches, like one that can't reach the container runtime, has no teardown to delay a retry, so the automatic launch it allows
		// tries once more at once, and its failure delays the next launch of the application.
		auto UpdateDependencies = g_OnScopeExit / [this]
			{
				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		co_await (fp_EnsureEnvironmentStarted(pEnvironment) % "Failed to start environment" % Auditor);

		// An environment that runs, like a VM in its window or one that another start started, counts as started without a check of the shutdown,
		// which can have begun meanwhile. The refusal keeps the stop mark.
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		KeepStopMarkAtShutdown.f_Clear();
		++pEnvironment->m_nSucceededExplicitStarts;

		Auditor.f_Info(fg_Format("Started environment '{}'", _Name));

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_PullEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentPull"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Pull environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied pulling environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment pull, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment pull, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' is not a container environment", _Name));

		// A use of the Colima VM applies its changed settings, and would restart the VM while a --colima-settings batch still stops the
		// environments in it, so the pull is refused while a batch runs. A batch is refused while a replacement after a pull runs.
		auto fSettingsBatchError = [&]
			{
				return Auditor.f_Exception(fg_Format("The colima settings are being applied. Pull environment '{}' again when they are.", _Name));
			}
		;
		if (mp_nColimaSettingsBatches && fp_UseOwnColimaSystem(pEnvironment))
			co_return fSettingsBatchError();

		// The runtime of an environment without a container or data volume can change while the image downloads. The image is then in the other
		// runtime, so the pull is refused. An empty runtime and the explicit platform default are the same runtime.
		auto PullRuntimeSettings = pEnvironment->m_Settings;
		auto fRuntimeChanged = [&]
			{
				return (pEnvironment->m_Settings.f_ChangedSettings(PullRuntimeSettings) & EEnvironmentSetting_ContainerRuntime) != EEnvironmentSetting_None;
			}
		;
		auto fRuntimeChangedError = [&]
			{
				return Auditor.f_Exception(fg_Format("The container runtime of environment '{}' changed during the pull. Pull it again.", _Name));
			}
		;

		// The uses of a Colima VM below don't span the idle waits or the stop, which can wait for launches or a start that wait for a restart of
		// the VM.
		{
			auto ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment, true) % "Failed to start the container system" % Auditor);

			// A batch that began while the use of the VM was acquired would wait for the download to end before it restarts the VM.
			if (mp_nColimaSettingsBatches && fp_UseOwnColimaSystem(pEnvironment))
				co_return fSettingsBatchError();

			if (fRuntimeChanged())
				co_return fRuntimeChangedError();

			// A failed image pull must leave the existing container in place. An image changed in the settings during the pull recreates the
			// container at its next start anyway, so the replacement doesn't check that the pulled image is still the configured one.
			co_await (fp_PullEnvironmentContainerImage(pEnvironment) % "Failed to pull environment image" % Auditor);
		}

		// Both idle waits share one guest deadline, which closes the file applies from that time also while the container system is acquired.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;

		// Applications stopped for replacement must wait until the replacement finishes, even if it fails. The file apply closure ends first,
		// also when an idle wait reaches the guest deadline, since the pass retries the updates deferred while file applies were refused.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);

		// Close update admission so the replacement cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine
		// through the actor queue, where an update can be admitted first, so wait again with admission closed. Admission reopens before the
		// restart.
		++pEnvironment->m_nUpdateAdmissionClosed;
		auto ReopenUpdateAdmission = g_OnScopeExit / [pEnvironment]
			{
				--pEnvironment->m_nUpdateAdmissionClosed;
			}
		;

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// A restart of the Colima VM in progress has stopped the environment and starts it again when it ends, so read the running state with a
		// use of the VM, which waits for that restart. A restart after that leaves the environment to this replacement.
		bool bWasStarted = false;
		{
			if (mp_nColimaSettingsBatches && fp_UseOwnColimaSystem(pEnvironment))
				co_return fSettingsBatchError();

			if (fRuntimeChanged())
				co_return fRuntimeChangedError();

			auto ContainerSystemUse = co_await (fp_EnsureContainerSystem(pEnvironment, true) % "Failed to start the container system" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			if (mp_nColimaSettingsBatches && fp_UseOwnColimaSystem(pEnvironment))
				co_return fSettingsBatchError();

			if (fRuntimeChanged())
				co_return fRuntimeChangedError();

			// Read the running state after the image pull because a start or stop may have occurred while the pull was suspended. An environment
			// that a --colima-settings batch or an --environment-restart stopped counts as started: their start fails while the replacement runs,
			// so the replacement starts it.
			bWasStarted = pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bSettingsRestartPending || pEnvironment->m_nRestartsPending;

			// Overlapping replacements and removals can delete a container created under the same name.
			if (pEnvironment->m_bReplacingContainerAfterPull)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is already being replaced after a pull", _Name));

			if (pEnvironment->m_bRemoving)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' is being removed", _Name));

			pEnvironment->m_bReplacingContainerAfterPull = true;
		}

		TCAsyncResult<void> ReplaceResult;
		{
			auto ClearReplacing = g_OnScopeExit / [pEnvironment]
				{
					pEnvironment->m_bReplacingContainerAfterPull = false;
				}
			;

			// The use of the Colima VM above can suspend while the container runs, where a file apply or an OS package installation can start. The
			// file applies stay closed until the stop below has begun. A wait or stop that fails goes on to the start below like a failed
			// replacement, since a --colima-settings batch that this replacement took over doesn't start the environment.
			auto IdleResult = co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure).f_Wrap();
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			TCAsyncResult<void> StopResult;
			if (IdleResult)
				StopResult = co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap();

			if (!IdleResult)
				ReplaceResult.f_SetException(DMibErrorInstance("Failed to wait for the environment applications: {}"_f << IdleResult.f_GetExceptionStr()));
			else if (!StopResult)
				ReplaceResult.f_SetException(DMibErrorInstance("Failed to stop environment: {}"_f << StopResult.f_GetExceptionStr()));
			else
			{
				{
					auto ContainerSystemUse = co_await fp_EnsureContainerSystem(pEnvironment).f_Wrap();
					if (!ContainerSystemUse)
						ReplaceResult.f_SetException(ContainerSystemUse.f_GetException());
					else
						ReplaceResult = co_await fp_RemoveEnvironmentContainer(pEnvironment).f_Wrap();
				}

				if (ReplaceResult)
				{
					pEnvironment->m_ContainerFingerprint = {};
					ReplaceResult = co_await fp_UpdateEnvironmentJson(pEnvironment).f_Wrap();
				}
			}
		}

		pFileApplyClosure.f_Clear();
		ReopenUpdateAdmission.f_Clear();
		--pEnvironment->m_nUpdateAdmissionClosed;

		// A replacement that fails, like a removal of the old container that times out, still starts an environment that was started, with the
		// container it has then, as the start of a --colima-settings batch that this replacement took over has failed. A removal or shutdown that
		// began meanwhile stops it instead.
		if (bWasStarted && !pEnvironment->m_bStoppedManually && !pEnvironment->m_bDeleted && !pEnvironment->m_bRemoving && !mp_bStoppingApp)
		{
			auto StartResult = co_await fp_EnsureEnvironmentStarted(pEnvironment).f_Wrap();
			if (!StartResult)
			{
				if (!ReplaceResult)
				{
					co_return Auditor.f_Exception
						(
							"Failed to replace the container: {}. Failed to start environment: {}"_f << ReplaceResult.f_GetExceptionStr() << StartResult.f_GetExceptionStr()
						)
					;
				}

				co_return Auditor.f_Exception("Failed to start environment: {}"_f << StartResult.f_GetExceptionStr());
			}
		}

		if (!ReplaceResult)
			co_return Auditor.f_Exception("Failed to replace the container: {}"_f << ReplaceResult.f_GetExceptionStr());

		if (fRuntimeChanged())
			co_return fRuntimeChangedError();

		Auditor.f_Info(fg_Format("Pulled environment '{}'", _Name));

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StopEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentStop"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Stop environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied stopping environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment stop, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment stop, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;

		// A restart that came before this stop and still waits gives way to it, also when it resumes first
		pEnvironment->f_CountManualStopRequest();

		// An --environment-start or --environment-restart that runs during the waits supersedes this stop, also before the stop marks the
		// environment stopped manually.
		umint nExplicitStarts = pEnvironment->m_nExplicitStarts;
		auto fStartedMeanwhile = [&]
			{
				return pEnvironment->m_nExplicitStarts != nExplicitStarts;
			}
		;

		// The idle waits share one guest deadline, which closes the file applies from that time also between the waits and during the stop.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithExplicitStart = true;

		// After a stop, applications that waited for a retry of the environment or for the settings restart of a batch no longer do, as the stop
		// prevents both. The file apply closure ends first, also when the stop fails, as when an idle wait reaches the guest deadline, since the
		// pass retries the updates deferred while file applies were refused.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		// The closure marks the stop pending, also before its first idle wait, so a guest-requested restart doesn't begin meanwhile
		pFileApplyClosure->f_AddEnvironment(pEnvironment);
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);

		// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through the
		// actor queue, where an update can be admitted first, so wait again with admission closed. The closure holds it, so an explicit start that
		// supersedes this stop reopens it at once.
		pFileApplyClosure->f_CloseUpdateAdmission();

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// Only an in-guest shutdown request can reach the VM hosted by a window client here. The agent can disconnect during the waits, so this is
		// checked again right before the stop.
		auto fWindowAgentError = [&]() -> CStr
			{
				if (pEnvironment->m_bWindowOpen && !pEnvironment->m_AgentInterface)
					return fg_Format("Environment '{}' runs in a window and its agent is not connected. Close the window to stop it.", _Name);

				return {};
			}
		;

		if (CStr Error = fWindowAgentError(); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		if (fStartedMeanwhile())
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was started while it waited to stop", _Name));

		// Mark the environment manually stopped before stopping its applications so automatic launches do not bring it back. A failed wait
		// below leaves the mark, which this command or --environment-start run again resolves.
		co_await (fp_SetEnvironmentStoppedManually(pEnvironment, true) % "Failed to save environment state" % Auditor);

		// An operation that started during the save can have an update admitted, so the last idle wait directly precedes the stop.
		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		if (!pEnvironment->m_bStoppedManually || fStartedMeanwhile())
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was started while it waited to stop", _Name));

		if (CStr Error = fWindowAgentError(); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

		co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);

		Auditor.f_Info(fg_Format("Stopped environment '{}'", _Name));

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_RestartEnvironment(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentRestart"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Restart environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied restarting environment" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment restart, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment restart, environment name)", Permissions["Environment"]);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			co_return Auditor.f_Exception(fg_Format("No such environment '{}'", _Name));

		auto pEnvironment = *pFindEnvironment;
		umint nManualStopRequests = pEnvironment->m_nManualStopRequests;

		// The idle waits share one guest deadline, which closes the file applies from that time also between the waits and during the stop.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithManualStop = true;

		// Run dependency handling after a restart attempt because applications could not launch while the environment was stopping. The file
		// apply closure ends first, also when the restart fails, as when its first idle wait reaches the guest deadline, since the pass retries the
		// updates deferred while file applies were refused.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
		if (pEnvironment->m_bDeleted)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

		// From before it clears the manual-stop mark to its end, the restart counts in m_nRestartsPending, so a container replacement after a pull
		// that comes meanwhile, which fails the start of the restart, starts the environment itself, also one that was stopped manually.
		bool bRestartPending = false;
		auto EndRestartPending = g_OnScopeExit / [pEnvironment, &bRestartPending]
			{
				if (bRestartPending)
					--pEnvironment->m_nRestartsPending;
			}
		;

		// Shutdown can begin after the restart cleared the manual-stop mark, during its waits, its stop or its start, and then refuses or ends
		// the start. The environment keeps the mark it had, as with an --environment-start, so it doesn't start with the next AppManager, unless
		// an explicit start succeeded since the restart cleared it.
		bool bWasStoppedManually = false;
		umint nExplicitStarts = 0;
		umint nSucceededExplicitStarts = 0;
		auto EndKeepingStopMark = g_OnScopeExit / [pEnvironment, &bWasStoppedManually]
			{
				if (bWasStoppedManually)
					--pEnvironment->m_nStartsKeepingStopMark;
			}
		;

		auto KeepStopMarkAtShutdown = co_await fg_AsyncDestroyLogError
			(
				[this, pEnvironment, &bWasStoppedManually, &nExplicitStarts, &nSucceededExplicitStarts]() -> TCFuture<void>
				{
					if
					(
						!bWasStoppedManually
						|| pEnvironment->m_nExplicitStarts != nExplicitStarts
						|| pEnvironment->m_nSucceededExplicitStarts != nSucceededExplicitStarts
						|| !(mp_bStoppingApp || mp_State.m_bStoppingApp)
					)
					{
						return g_Void;
					}

					return (fp_SetEnvironmentStoppedManually(pEnvironment, true) % ("Failed to keep environment '{}' stopped manually"_f << pEnvironment->m_Name)).f_Dispatch();
				}
			)
		;

		{
			// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through
			// the actor queue, where an update can be admitted first, so wait again with admission closed. The closure holds it until the restart's
			// stop ends, so an --environment-stop that supersedes this restart reopens it at once.
			pFileApplyClosure->f_CloseUpdateAdmission();

			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			// An --environment-stop that came during the waits supersedes this restart, so its mark stays, and the restart doesn't count as an
			// explicit start that would supersede the stop.
			if (pEnvironment->m_nManualStopRequests != nManualStopRequests)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it waited to restart", _Name));

			// The VM window client owns the machine, so a window session that opened while the restart waited refuses it. Restarting here would
			// only shut the VM down. The refusal keeps the stop mark of an environment stopped with --environment-stop, so it isn't started later.
			auto fWindowOpenError = [&]
				{
					return Auditor.f_Exception(fg_Format("Environment '{}' is open in a window. Close the window to restart it.", _Name));
				}
			;
			if (pEnvironment->m_bWindowOpen)
				co_return fWindowOpenError();

			// Shutdown refuses the start of the restart, which then keeps the mark and the --environment-stops that wait, as a start does
			if (mp_bStoppingApp || mp_State.m_bStoppingApp)
				co_return Auditor.f_Exception("The AppManager is stopping");

			bool bClearsStopMark = pEnvironment->m_bStoppedManually;
			bWasStoppedManually = pEnvironment->f_BeginStartKeepingStopMark();
			nExplicitStarts = pEnvironment->f_CountExplicitStart();
			nSucceededExplicitStarts = pEnvironment->m_nSucceededExplicitStarts;

			bRestartPending = true;
			++pEnvironment->m_nRestartsPending;

			co_await (fp_SetEnvironmentStoppedManually(pEnvironment, false) % "Failed to save environment state" % Auditor);

			// An operation that started during the save can have an update admitted, so the last idle wait follows it.
			co_await (fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % "Failed to wait for the environment applications" % Auditor);
			if (pEnvironment->m_bDeleted)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was removed", _Name));

			// An --environment-stop that ran during the waits supersedes this restart, also one that gave way to an --environment-start, which
			// leaves the environment running.
			if (pEnvironment->m_bStoppedManually || pEnvironment->m_nManualStopRequests != nManualStopRequests)
				co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it waited to restart", _Name));

			if (pEnvironment->m_bWindowOpen)
			{
				// An --environment-start after this restart cleared the mark keeps it cleared, and a start that overlaps this restart and cleared
				// the mark itself still runs, so the mark stays cleared for it. Overlapping restarts are concurrent commands of an operator,
				// who sees their refusals and can stop the environment again, so a restart that inherited the mark from another one doesn't restore it.
				if (bClearsStopMark && pEnvironment->m_nExplicitStarts == nExplicitStarts)
					co_await (fp_SetEnvironmentStoppedManually(pEnvironment, true) % "Failed to save environment state" % Auditor);

				co_return fWindowOpenError();
			}

			co_await (fp_StopEnvironmentInternal(pEnvironment) % "Failed to stop environment" % Auditor);
		}

		pFileApplyClosure.f_Clear();

		// An --environment-stop that came during the stop of the restart supersedes its start
		if (pEnvironment->m_nManualStopRequests != nManualStopRequests)
			co_return Auditor.f_Exception(fg_Format("Environment '{}' was stopped while it restarted", _Name));

		co_await (fp_EnsureEnvironmentStarted(pEnvironment) % "Failed to start environment" % Auditor);

		// An environment that runs, like a VM in its window or one that another start started, counts as started without a check of the shutdown,
		// which can have begun meanwhile. The refusal keeps the stop mark.
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is stopping");

		KeepStopMarkAtShutdown.f_Clear();
		++pEnvironment->m_nSucceededExplicitStarts;

		Auditor.f_Info(fg_Format("Restarted environment '{}'", _Name));

		co_return {};
	}

	CAppManagerActor::CFileApplyClosure::~CFileApplyClosure()
	{
		for (auto &pEnvironment : m_Environments)
		{
			pEnvironment->m_FileApplyClosures.f_Remove(this);
			if (m_bClosed)
				--pEnvironment->m_nGuestWorkClosed;
			if (m_bUpdateAdmissionClosed)
				--pEnvironment->m_nUpdateAdmissionClosed;
		}
	}

	void CAppManagerActor::CFileApplyClosure::f_AddEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment == _pEnvironment)
				return;
		}

		m_Environments.f_Insert(_pEnvironment);
		_pEnvironment->m_FileApplyClosures[this];
		if (m_bClosed)
			++_pEnvironment->m_nGuestWorkClosed;
		if (m_bUpdateAdmissionClosed)
			++_pEnvironment->m_nUpdateAdmissionClosed;
	}

	// The batches that leave an environment running, as when they skip or fail to stop it, remove it, so their deadline doesn't refuse its guest
	// work while they go on with the others.
	void CAppManagerActor::CFileApplyClosure::f_RemoveEnvironment(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		for (umint iEnvironment = 0; iEnvironment < m_Environments.f_GetLen(); ++iEnvironment)
		{
			if (m_Environments[iEnvironment] != _pEnvironment)
				continue;

			_pEnvironment->m_FileApplyClosures.f_Remove(this);
			if (m_bClosed)
				--_pEnvironment->m_nGuestWorkClosed;
			if (m_bUpdateAdmissionClosed)
				--_pEnvironment->m_nUpdateAdmissionClosed;

			m_Environments.f_Remove(iEnvironment);
			return;
		}
	}

	void CAppManagerActor::CFileApplyClosure::f_Close()
	{
		if (m_bClosed || m_bEnded)
			return;

		m_bClosed = true;
		for (auto &pEnvironment : m_Environments)
			++pEnvironment->m_nGuestWorkClosed;
	}

	void CAppManagerActor::CFileApplyClosure::f_CloseUpdateAdmission()
	{
		if (m_bUpdateAdmissionClosed || m_bEnded)
			return;

		m_bUpdateAdmissionClosed = true;
		for (auto &pEnvironment : m_Environments)
			++pEnvironment->m_nUpdateAdmissionClosed;
	}

	void CAppManagerActor::CFileApplyClosure::f_End()
	{
		m_bEnded = true;
		m_Deadline = fp64::fs_Inf();

		if (m_bUpdateAdmissionClosed)
		{
			m_bUpdateAdmissionClosed = false;
			for (auto &pEnvironment : m_Environments)
				--pEnvironment->m_nUpdateAdmissionClosed;
		}

		if (!m_bClosed)
			return;

		m_bClosed = false;
		for (auto &pEnvironment : m_Environments)
			--pEnvironment->m_nGuestWorkClosed;
	}

	// _GuestDeferralsEnd uses the monotonic clock of CAppManagerGuestDeferral::fs_Now so callers can share a deadline across waits. In container
	// and VM environments, count work waiting only for the guest until the earlier of that deadline and the limit measured from this wait's
	// start. The cutoff applies even to work that starts during this wait, including standalone scripts, and leaves the underlying deferrals
	// intact. Active file applies retain their own timeouts, and the hour allowed for host work doesn't count the time spent waiting for them.
	// With _bOnlyWhileStarted, the wait ends when the environment isn't started, since its applications' launches then wait for a start that
	// waits for the Colima restart that waits here.
	auto CAppManagerActor::fp_WaitForEnvironmentIdle
		(
			TCSharedPointer<CEnvironment> _pEnvironment
			, fp64 _GuestDeferralsEnd
			, bool _bOnlyWhileStarted
			, TCSharedPointer<CFileApplyClosure> _pFileApplyClosure
		)
		-> TCFuture<void>
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		fp64 WaitStart = CAppManagerGuestDeferral::fs_Now();
		fp64 PreviousCheck = WaitStart;
		fp64 FileApplyWaitSeconds = 0.0;
		fp64 GuestDeferralsEnd = fg_Min(_GuestDeferralsEnd, WaitStart + CAppManagerGuestDeferral::mc_LimitSeconds);
		bool bGuest = _pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local;

		// From the first check past the guest deadline, refuse new file applies so that staggered ones can't keep the wait going, and drain the
		// ones already running. Admission reopens when this wait returns, or with _pFileApplyClosure when the caller drops it: a caller that stops
		// the environment passes the same closure to all of its waits and keeps it through the start of the stop, since an install still staging
		// when the deadline passed would otherwise start its file apply between the waits, during a save between them, or before the stop. A batch
		// that shares the deadline adds all of its environments to one closure with that deadline first, so the deadline also closes the
		// environments it reaches later, while it waits for or stops the earlier ones. A closure that ended, as the one of a superseded stop, ends
		// the wait.
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = _pFileApplyClosure;
		if (!pFileApplyClosure)
			pFileApplyClosure = fg_Construct();
		pFileApplyClosure->f_AddEnvironment(_pEnvironment);

		// An interrupted application update can leave incomplete files.
		while (true)
		{
			if (_pEnvironment->m_bDeleted || pFileApplyClosure->m_bEnded)
				co_return {};

			if (_bOnlyWhileStarted && !_pEnvironment->f_IsStarted())
				co_return {};

			fp64 Now = CAppManagerGuestDeferral::fs_Now();
			bool bGuestDeferralsEnded = bGuest && Now >= GuestDeferralsEnd;

			if (bGuestDeferralsEnded)
				pFileApplyClosure->f_Close();

			bool bInProgress = false;
			for (auto &pApplication : mp_Applications)
			{
				if (pApplication->m_Settings.m_LaunchEnvironment != _pEnvironment->m_Name || !pApplication->f_IsInProgress())
					continue;

				if (!bGuest || !pApplication->f_InProgressWaitsOnlyForGuest() || !bGuestDeferralsEnded)
				{
					bInProgress = true;
					break;
				}
			}

			if (_pEnvironment->m_nPendingInstalls > _pEnvironment->m_nPendingInstallGuestWaits || (_pEnvironment->m_nPendingInstalls && !bGuestDeferralsEnded))
				bInProgress = true;

			// Configuration can install OS packages. Stopping a container during installation can leave its packages broken. This wait's
			// deadline bounds guest configurations and updates, since a deferral that continues an earlier one can end as a new installation
			// starts.
			if (_pEnvironment->m_nPendingAgentConfigurations && !bGuestDeferralsEnded)
				bInProgress = true;

			if (!_pEnvironment->m_AgentUpdateInProgress.f_IsEmpty() && !bGuestDeferralsEnded)
				bInProgress = true;

			// An error script can keep running after its application operation ends.
			if (_pEnvironment->m_nRunningScripts && !bGuestDeferralsEnded)
				bInProgress = true;

			// A file apply interrupted by a stop leaves incomplete files. Host-initiated applies are bounded by their own timeout and can
			// outlast the guest deferral deadline.
			bool bFileApplies = _pEnvironment->m_nFileApplies != 0;
			if (bFileApplies)
			{
				bInProgress = true;
				FileApplyWaitSeconds += Now - PreviousCheck;
			}

			if (!bInProgress)
				co_return {};

			PreviousCheck = Now;

			// The hour also counts guest work. Guest work that lasts until its deadline is not a normal path, so host work still running then
			// isn't given another hour.
			if (Now - WaitStart - FileApplyWaitSeconds > 1_hours && !bFileApplies)
				co_return DMibErrorInstance("Operations kept the applications of environment '{}' busy for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(10.0);
		}
	}

	// Returns the first application preventing automatic restarts of _Environment, or an empty name. The same application requests can prevent
	// host reboots.
	CStr CAppManagerActor::fp_FindApplicationPreventingEnvironmentRestart(CEnvironment const &_Environment)
	{
		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment != _Environment.m_Name)
				continue;

			if (fp_ApplicationPreventsReboot(*pApplication, CAppManagerGuestDeferral::fs_Now()))
				return pApplication->m_Name;
		}

		return {};
	}

	TCFuture<void> CAppManagerActor::fp_RestartEnvironmentWhenIdle(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		// The VM window client owns the machine. Restarting here would only shut it down. Closing the window attempts to restore an environment
		// that had been active unless it has been stopped manually.
		if (_pEnvironment->m_bWindowOpen)
			co_return DMibErrorInstance("Environment '{}' is open in a window. Close the window to restart it."_f << _pEnvironment->m_Name);

		// Coalesce guest restart requests while waiting so the request rate cannot queue repeated restarts.
		if (_pEnvironment->m_bRestartWhenIdlePending)
			co_return {};

		_pEnvironment->m_bRestartWhenIdlePending = true;
		auto ClearRestartPending = g_OnScopeExit / [_pEnvironment]
			{
				_pEnvironment->m_bRestartWhenIdlePending = false;
			}
		;

		// A manual restart takes over the pending restart. A manual stop, window session, removal or AppManager shutdown cancels it, since the
		// shutdown stops the environment itself. A manual stop cancels it from its start, before it marks the environment stopped manually, also
		// one that was pending when the restart was requested. The request handler checks that the guest may request restarts, and a settings
		// change while the restart waits doesn't cancel it.
		umint nStops = _pEnvironment->m_nStops;
		umint nManualStopRequests = _pEnvironment->m_nManualStopRequests;
		auto fSuperseded = [&]
			{
				return _pEnvironment->m_bDeleted
					|| _pEnvironment->m_bStopping
					|| _pEnvironment->m_bStoppedManually
					|| _pEnvironment->m_nManualStopRequests != nManualStopRequests
					|| _pEnvironment->f_ManualStopPending()
					|| _pEnvironment->m_bWindowOpen
					|| _pEnvironment->m_nStops != nStops
					|| mp_bStoppingApp
					|| mp_State.m_bStoppingApp
				;
			}
		;

		CStopwatch Stopwatch{true};

		// An application can request reboot prevention while the other operations finish, so check both together. Container and VM agent
		// activity and application requests share one guest deferral deadline. At expiry, continue the restart checks without those deferrals.
		bool bGuest = _pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local;
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		auto fRestartPrevented = [&]
			{
				if (bGuest && CAppManagerGuestDeferral::fs_Now() >= GuestDeferralsEnd)
					return false;

				return !fp_FindApplicationPreventingEnvironmentRestart(*_pEnvironment).f_IsEmpty();
			}
		;

		// The deadline closes the file applies from that time also while restart prevention holds the restart, between the checks and during the
		// stop
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bEndsWithManualStop = true;
		pFileApplyClosure->m_bEndsWithStop = true;
		pFileApplyClosure->f_AddEnvironment(_pEnvironment);

		// Run dependency handling after a restart attempt because applications could not launch while the environment was stopping. The file
		// apply closure ends first, also when the restart fails, as when its first idle wait reaches the guest deadline, since the pass retries the
		// updates deferred while file applies were refused.
		auto UpdateDependencies = g_OnScopeExit / [this, &pFileApplyClosure]
			{
				pFileApplyClosure.f_Clear();

				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		while (true)
		{
			if (fSuperseded())
				co_return {};

			if (!fRestartPrevented())
			{
				co_await (fp_WaitForEnvironmentIdle(_pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

				if (fSuperseded())
					co_return {};

				if (!fRestartPrevented())
					break;
			}

			if (!bGuest && Stopwatch.f_GetTime() > 1_hours)
				co_return DMibErrorInstance("Aborted the restart of environment '{}': its applications prevented the restart for an hour"_f << _pEnvironment->m_Name);

			co_await fg_Timeout(10.0);
		}

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Restarting environment '{}'", _pEnvironment->m_Name);

		// As for --environment-restart, a container replacement after a pull that comes from the stop on starts the environment itself.
		bool bRestartPending = false;
		auto EndRestartPending = g_OnScopeExit / [_pEnvironment, &bRestartPending]
			{
				if (bRestartPending)
					--_pEnvironment->m_nRestartsPending;
			}
		;

		{
			// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine through
			// the actor queue, where an update can be admitted first, so wait again with admission closed. The guest deadline applies to the idle
			// waits. Stop calls have their own timeouts. The closure holds admission closed until the restart's stop ends, so a stop or an
			// --environment-stop that supersedes this restart reopens it at once.
			pFileApplyClosure->f_CloseUpdateAdmission();

			co_await (fp_WaitForEnvironmentIdle(_pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure) % CStr("Aborted the restart of environment '{}'"_f << _pEnvironment->m_Name));

			// Restart prevention is checked before admission closes. A prevention that an application requests while this wait finishes the work
			// admitted in between doesn't hold the restart.
			if (fSuperseded())
				co_return {};

			// Requests until the stop begins are coalesced into this restart, whose start uses the newest agent files. Clear the pending flag as
			// the stop begins so a later request for newer agent files can be considered. A request received while m_bStopping is set is
			// superseded.
			ClearRestartPending.f_Clear();
			_pEnvironment->m_bRestartWhenIdlePending = false;

			bRestartPending = true;
			++_pEnvironment->m_nRestartsPending;

			// The deadline keeps closing the file applies during the restart's own stop
			pFileApplyClosure->m_bEndsWithStop = false;

			co_await fp_StopEnvironmentInternal(_pEnvironment);
		}

		pFileApplyClosure.f_Clear();

		// A manual stop, removal or shutdown can supersede the restart while the stop is suspended. The shutdown begins before it sets
		// mp_bStoppingApp.
		if
		(
			_pEnvironment->m_bDeleted
			|| _pEnvironment->m_bStoppedManually
			|| _pEnvironment->m_nManualStopRequests != nManualStopRequests
			|| _pEnvironment->f_ManualStopPending()
			|| mp_bStoppingApp
			|| mp_State.m_bStoppingApp
		)
		{
			co_return {};
		}

		co_await fp_EnsureEnvironmentStarted(_pEnvironment);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentAdd(CStr _Name, CEnvironmentSettings _Settings)
	{
		CAppManagerActor::CEnvironmentSettings EnvironmentSettings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		EnvironmentSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		co_return co_await m_pThis->fp_AddEnvironment
			(
				_Name
				, EnvironmentSettings
				, ChangedSettings
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Add: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentRemove(CStr _Name)
	{
		co_return co_await m_pThis->fp_RemoveEnvironment
			(
				_Name
				, false
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Remove: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentChangeSettings(CStr _Name, CEnvironmentSettings _Settings)
	{
		CAppManagerActor::CEnvironmentSettings EnvironmentSettings;
		EEnvironmentSetting ChangedSettings = EEnvironmentSetting_None;
		EnvironmentSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		co_return co_await m_pThis->fp_ChangeEnvironmentSettings
			(
				_Name
				, EnvironmentSettings
				, ChangedSettings
				, [](CStr const &_Info)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment Change Settings: {}", _Info);
				}
				, fg_GetCallingHostInfo()
			)
		;
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentStart(CStr _Name)
	{
		co_return co_await m_pThis->fp_StartEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentPull(CStr _Name)
	{
		co_return co_await m_pThis->fp_PullEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentStop(CStr _Name)
	{
		co_return co_await m_pThis->fp_StopEnvironment(_Name, fg_GetCallingHostInfo());
	}

	TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_EnvironmentRestart(CStr _Name)
	{
		co_return co_await m_pThis->fp_RestartEnvironment(_Name, fg_GetCallingHostInfo());
	}

	auto CAppManagerActor::CAppManagerInterfaceImplementation::f_GetEnvironments() -> TCFuture<TCMap<CStr, CEnvironmentInfo>>
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["//Command//"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentEnum"}};

		// Reserved prefixes distinguish an environment from an application with the same name.
		for (auto &pEnvironment : pThis->mp_Environments)
		{
			auto &Environment = *pEnvironment;

			Permissions[CStr("Environment//{}"_f << Environment.m_Name)] =
				{
					CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", Environment.m_Name)}
					.f_Description("Access environment {} in AppManager"_f << Environment.m_Name)
				}
			;
		}

		// Report application names only to callers with access, even if a referenced application has yet to be installed.
		TCSet<CStr> ApplicationNames;
		for (auto &pApplication : pThis->mp_Applications)
			ApplicationNames[pApplication->m_Name];

		for (auto &pEnvironment : pThis->mp_Environments)
		{
			for (auto *pName : {&pEnvironment->m_Settings.m_AgentApplication, &pEnvironment->m_Settings.m_ParentApplication})
			{
				if (!pName->f_IsEmpty())
					ApplicationNames[*pName];
			}
		}

		for (auto &ApplicationName : ApplicationNames)
		{
			Permissions[CStr("Application//{}"_f << ApplicationName)] =
				{
					CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", ApplicationName)}.f_Description("Access application {} in AppManager"_f << ApplicationName)
				}
			;
		}

		auto HasPermissions = co_await (pThis->mp_Permissions.f_HasPermissions("Enumerate environments in AppManager", Permissions) % "Permission denied enumerating environments" % Auditor);

		if (!HasPermissions["//Command//"])
			co_return Auditor.f_AccessDenied("(Environment enum)", Permissions["//Command//"]);

		auto fHasApplicationPermission = [&](CStr const &_Application)
			{
				auto pHasPermission = HasPermissions.f_FindEqual(CStr("Application//{}"_f << _Application));
				return pHasPermission && *pHasPermission;
			}
		;

		TCMap<CStr, CEnvironmentInfo> OutputEnvironments;
		for (auto &pEnvironment : pThis->mp_Environments)
		{
			auto &Environment = *pEnvironment;

			auto pHasPermission = HasPermissions.f_FindEqual(CStr("Environment//{}"_f << Environment.m_Name));
			if (!pHasPermission || !*pHasPermission)
				continue;

			auto &OutputEnvironment = OutputEnvironments[Environment.m_Name] = pThis->fp_GetEnvironmentInfo(Environment);

			if (!OutputEnvironment.m_AgentApplication.f_IsEmpty() && !fHasApplicationPermission(OutputEnvironment.m_AgentApplication))
				OutputEnvironment.m_AgentApplication.f_Clear();

			if (!OutputEnvironment.m_ParentApplication.f_IsEmpty() && !fHasApplicationPermission(OutputEnvironment.m_ParentApplication))
				OutputEnvironment.m_ParentApplication.f_Clear();

			for (auto iApplication = OutputEnvironment.m_Applications.f_GetIterator(); iApplication;)
			{
				if (fHasApplicationPermission(*iApplication))
					++iApplication;
				else
					iApplication.f_Remove();
			}
		}

		Auditor.f_Info("Enum environments");
		co_return fg_Move(OutputEnvironments);
	}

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

		auto Result = co_await fp_AddEnvironment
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

		auto Result = co_await fp_ChangeEnvironmentSettings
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

		auto Result = co_await fp_RemoveEnvironment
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
		auto Result = co_await fp_StartEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StopEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await fp_StopEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RestartEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await fp_RestartEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_PullEnvironment(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto Result = co_await fp_PullEnvironment(_Params["Name"].f_String(), fg_GetCallingHostInfo()).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	// The command is printed for callers to run using their own host access to the runtime, so it requires only command-line access.
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnvironmentBash(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();
		CStr Shell = _Params["Shell"].f_String();

		auto *pFindEnvironment = mp_Environments.f_FindEqual(Name);
		if (!pFindEnvironment)
		{
			co_await _pCommandLine->f_StdErr("No such environment '{}'\n"_f << Name);
			co_return 1;
		}

		auto pEnvironment = *pFindEnvironment;

		if (pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' is not a container environment\n"_f << Name);
			co_return 1;
		}

		CStr Executable = fp_GetContainerRuntimeExecutable(pEnvironment);
		bool bOwnAppleContainerSystem = Executable == "container" && fp_UseOwnAppleContainerSystem();
		bool bOwnColimaSystem = fp_UseOwnColimaSystem(pEnvironment);

		TCVector<CStr> Parts;

		// The daemon's data location selects the AppManager-owned runtime. The generated command always uses sudo for the managed Apple
		// Container and Colima runtimes.
		if (bOwnAppleContainerSystem || bOwnColimaSystem)
		{
			Parts.f_Insert("sudo");
			Parts.f_Insert("env");
			if (bOwnAppleContainerSystem)
				Parts.f_Insert("CONTAINER_APP_ROOT=" + fp_GetAppleContainerAppRoot());
			else
				Parts.f_Insert("DOCKER_HOST=unix://" + (fp_GetColimaAppRoot() / "colima" / "default" / "docker.sock"));
		}

		Parts.f_Insert(fg_Move(Executable));
		Parts.f_Insert("exec");
		Parts.f_Insert("--interactive");
		Parts.f_Insert("--tty");
		Parts.f_Insert(fp_GetContainerName(pEnvironment));
		Parts.f_Insert(fg_Move(Shell));

		// Shell command substitution splits the output into words without interpreting printed quotes, so every argument must be a single word.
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

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_ColimaSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ColimaSettings"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Change colima settings in AppManager", Permissions, CallingHostInfo) % "Permission denied changing colima settings" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Colima settings, command)", Permissions["Command"]);

		int64 nCPUs = _Params["CPUCount"].f_Integer();
		int64 MemoryMB = _Params["MemoryMB"].f_Integer();
		int64 DiskGB = _Params["DiskGB"].f_Integer();

		bool bChanged = (nCPUs >= 0 && uint32(nCPUs) != mp_ColimaCPUCount) || (MemoryMB >= 0 && uint64(MemoryMB) != mp_ColimaMemoryMB) || (DiskGB >= 0 && uint64(DiskGB) != mp_ColimaDiskGB);

		// Attempt to stop each running or starting Colima environment before the first restart applies new settings to their shared VM. Restart
		// only environments whose stops succeeded.
		TCVector<TCSharedPointer<CEnvironment>> RestartEnvironments;
		if (bChanged)
		{
			TCVector<CStr> RestartNames;
			for (auto &pEnvironment : mp_Environments)
			{
				if (!fp_UseOwnColimaSystem(pEnvironment))
					continue;

				if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
					continue;

				RestartEnvironments.f_Insert(fg_TempCopy(pEnvironment));
				RestartNames.f_Insert(pEnvironment->m_Name);
			}

			co_await fp_CheckEnvironmentRestartAccess(RestartNames, "Restart environments to apply colima settings in AppManager", CallingHostInfo);

			// The first restart applies the settings to every environment that runs in the VM then. An environment that started while access was
			// checked wasn't checked, so the change is refused then, as when one was removed and added again under its name. Only the audit names
			// it, since the caller's access to it wasn't checked.
			for (auto &RunningName : fp_RunningColimaEnvironmentNames({}))
			{
				if (RestartNames.f_Contains(RunningName) < 0)
				{
					Auditor.f_Error(fg_Format("Colima environment '{}' started while access was checked", RunningName));
					co_return DMibErrorInstance("A Colima environment started while access was checked. Change the settings again.");
				}
			}

			for (auto &pEnvironment : RestartEnvironments)
			{
				auto *pCurrentEnvironment = mp_Environments.f_FindEqual(pEnvironment->m_Name);
				if (!pCurrentEnvironment || *pCurrentEnvironment != pEnvironment)
					co_return Auditor.f_Exception(fg_Format("Colima environment '{}' was removed while access was checked. Change the settings again.", pEnvironment->m_Name));
			}

			// The replacement after a pull uses the Colima VM after its stop, which would apply the new settings while the batch still stops
			// environments in the VM. The pull is refused while a batch runs. A restart of the VM that a use began before the batch, as the first
			// use of a pull that changed the shares, applies the previous settings, and the restarts of the batch or the next use of the VM, whose
			// configuration includes the sizing, apply the new ones.
			for (auto &pEnvironment : mp_Environments)
			{
				if (fp_UseOwnColimaSystem(pEnvironment) && pEnvironment->m_bReplacingContainerAfterPull)
				{
					Auditor.f_Error(fg_Format("Environment '{}' is being replaced after a pull", pEnvironment->m_Name));
					co_return DMibErrorInstance("A Colima environment is being replaced after a pull. Change the settings again when it is.");
				}
			}

			// A batch restarts the environments it stopped with the settings of the VM when it restarts them, so a change during the batch would
			// apply to environments whose restart access only the caller of the batch was checked for.
			if (mp_nColimaSettingsBatches)
				co_return Auditor.f_Exception("The Colima settings are being applied. Change the settings again when they are.");

			if (nCPUs >= 0)
				mp_ColimaCPUCount = uint32(nCPUs);
			if (MemoryMB >= 0)
				mp_ColimaMemoryMB = uint64(MemoryMB);
			if (DiskGB >= 0)
				mp_ColimaDiskGB = uint64(DiskGB);
		}

		// From the change of the settings until the batch below ended, automatic starts of the Colima environments wait for it
		COnScopeExitShared SettingsBatch;
		if (bChanged)
		{
			++mp_nColimaSettingsBatches;
			SettingsBatch = g_OnScopeExitShared / [this]
				{
					if (--mp_nColimaSettingsBatches == 0 && !mp_bStoppingApp)
						fp_UpdateApplicationDependencies();
				}
			;
		}

		auto fFormatValue = [](uint64 _Value) -> CStr
			{
				if (!_Value)
					return "default";

				return CStr::fs_ToStr(_Value);
			}
		;

		CStr Output = "CPU count: {}\n"
			"Memory MB: {}\n"
			"Disk GB: {}\n"_f
			<< fFormatValue(mp_ColimaCPUCount)
			<< fFormatValue(mp_ColimaMemoryMB)
			<< fFormatValue(mp_ColimaDiskGB)
		;

		if (!bChanged)
		{
			co_await _pCommandLine->f_StdOut(Output);
			co_return 0;
		}

		{
			auto &ColimaJson = mp_State.m_StateDatabase.m_Data["ColimaSettings"];
			ColimaJson["CPUCount"] = int64(mp_ColimaCPUCount);
			ColimaJson["MemoryMB"] = int64(mp_ColimaMemoryMB);
			ColimaJson["DiskGB"] = int64(mp_ColimaDiskGB);
		}

		co_await mp_State.m_StateDatabase.f_Save();

		// Continue saving and restarting environments to apply the settings if the client disconnects.
		bool bConnected = co_await fp_CommandLineProgress(_pCommandLine, true, Output, false);

		co_return co_await fp_RestartEnvironmentsForSettings(fg_Move(RestartEnvironments), _pCommandLine, bConnected);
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
				fAddProperty(Settings, "Runtime", Environment.m_ContainerRuntime);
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
				fAddProperty(Settings, "Memory MB", Environment.m_VMMemoryMB);
				fAddProperty(Settings, "Data disk GB", Environment.m_VMDataDiskGB);
			}

			if (Environment.m_MemoryLimitMB != 0)
				fAddProperty(Settings, "Memory limit MB", Environment.m_MemoryLimitMB);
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

	// A child application's directory is under its root application, so the root also contains any environment storage assigned to the child.
	// Only registered environments hold the application. The storage that a removed environment kept is data of the application, which its
	// removal keeps unless the data is deleted too.
	CStr CAppManagerActor::fp_FindEnvironmentStoringDataInApplication(CStr const &_Application)
	{
		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Settings.m_ParentApplication == _Application)
				return pEnvironment->m_Name;

			auto *pParent = mp_Applications.f_FindEqual(pEnvironment->m_Settings.m_ParentApplication);
			if (pParent && (*pParent)->m_Settings.m_ParentApplication == _Application)
				return pEnvironment->m_Name;
		}

		return {};
	}

	// A Local agent runs with AppManager privileges. An application account that can write the agent's source or state, including in child
	// application directories, would control files used by that privileged agent.
	CStr CAppManagerActor::fp_CheckLocalEnvironmentApplicationAccount(CStr const &_Application, CApplicationSettings const &_NewSettings)
	{
		bool bAccount = !_NewSettings.m_RunAsUser.f_IsEmpty();
		if (auto *pParent = mp_Applications.f_FindEqual(_NewSettings.m_ParentApplication); pParent && !(*pParent)->m_Settings.m_RunAsUser.f_IsEmpty())
			bAccount = true;

		if (!bAccount)
			return {};

		auto fInDirectoryTree = [&](CStr const &_UsedApplication)
			{
				if (_UsedApplication == _Application)
					return true;

				auto *pUsedApplication = mp_Applications.f_FindEqual(_UsedApplication);
				return pUsedApplication && (*pUsedApplication)->m_Settings.m_ParentApplication == _Application;
			}
		;

		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local)
				continue;

			// The host-platform alias can resolve to the self-update source.
			CStr AgentApplication = pEnvironment->m_Settings.m_AgentApplication;
			if (auto pAgentApplication = fp_FindAgentApplication(AgentApplication))
				AgentApplication = pAgentApplication->m_Name;

			if (fInDirectoryTree(pEnvironment->m_Settings.m_ParentApplication) || fInDirectoryTree(AgentApplication))
				return fg_Format("Local environment '{}' uses the directory of the application, which therefore cannot run as its own user", pEnvironment->m_Name);
		}

		return {};
	}

	// A Local agent runs with AppManager privileges. Its executable, source and state must live outside directories writable by configured
	// application accounts, including when a child application is under such a directory. The host-platform alias can resolve to the self-update
	// source, which cannot run as its own user.
	// This checks configured accounts at settings changes and at agent start. It does not check files still owned by an account removed from
	// settings.
	CStr CAppManagerActor::fp_CheckLocalEnvironmentAccounts(CEnvironmentSettings const &_Settings)
	{
		if (_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local)
			return {};

		auto fCheckDirectoryTree = [&](CStr const &_Application, ch8 const *_pUse) -> CStr
			{
				CStr Application = _Application;

				// Child application directories are only one level deep.
				for (umint iLevel = 0; iLevel < 2 && !Application.f_IsEmpty(); ++iLevel)
				{
					auto *pApplication = mp_Applications.f_FindEqual(Application);
					if (!pApplication)
						break;

					if (!(*pApplication)->m_Settings.m_RunAsUser.f_IsEmpty())
					{
						return fg_Format
							(
								"Local environments cannot {} the directory of application '{}', which runs as its own user, since the agent runs with the "
								"AppManager privileges"
								, _pUse
								, Application
							)
						;
					}

					Application = (*pApplication)->m_Settings.m_ParentApplication;
				}

				return {};
			}
		;

		if (CStr Error = fCheckDirectoryTree(_Settings.m_ParentApplication, "store their data in"); !Error.f_IsEmpty())
			return Error;

		// The self-update source selected by the host-platform alias can be a child of an application with a configured run-as account.
		CStr AgentApplication = _Settings.m_AgentApplication;
		if (auto pAgentApplication = fp_FindAgentApplication(AgentApplication))
			AgentApplication = pAgentApplication->m_Name;

		return fCheckDirectoryTree(AgentApplication, "run their agent from");
	}

	// Installs the files the agent runs under the environment's agent directory and returns the executable path. The version directory name
	// hashes deployment settings and file names, sizes and second-resolution write times. Swap Current atomically so a running container cannot
	// see a partial installation.
	TCFuture<CStr> CAppManagerActor::fp_GetEnvironmentAgentExecutable(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<CStr> _pError)
	{
		if (CStr Error = fp_CheckLocalEnvironmentAccounts(_pEnvironment->m_Settings); !Error.f_IsEmpty())
		{
			*_pError = fg_Move(Error);
			co_return {};
		}

		TCVector<CStr> Candidates;

		if (_pEnvironment->m_Settings.m_AgentApplication.f_IsEmpty())
		{
			if (_pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local)
			{
				*_pError = "Environment '{}' has no agent application configured. Set one with --agent-application."_f << _pEnvironment->m_Name;
				co_return {};
			}

			Candidates.f_Insert(CFile::fs_GetProgramPath());
		}
		else
		{
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*_pEnvironment);
			if (!pAgentApplication)
			{
				*_pError = "Agent application '{}' for environment '{}' is not installed"_f << _pEnvironment->m_Settings.m_AgentApplication << _pEnvironment->m_Name;
				co_return {};
			}

			CStr Directory = pAgentApplication->f_GetDirectory();

			if (!pAgentApplication->m_Settings.m_Executable.f_IsEmpty())
				Candidates.f_Insert(Directory / pAgentApplication->m_Settings.m_Executable);
			Candidates.f_Insert(Directory / CFile::fs_GetFile(CFile::fs_GetProgramPath()));
#ifdef DPlatformFamily_Windows
			Candidates.f_Insert(Directory / "AppManager.exe");
#else
			Candidates.f_Insert(Directory / "AppManager");
#endif
		}

		bool bContainer = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container;

		// Identify the agent from the deployment settings next to its executable because other processes can inherit its environment variables.
		CStr DeploymentSettings;
		{
			CEJsonSorted SettingsJson(EJsonType_Object);
			SettingsJson["EnvironmentAgent"] = true;
			SettingsJson["EnvironmentContainer"] = bContainer;
			SettingsJson["EnvironmentLocal"] = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local;
			SettingsJson["EnvironmentHostID"] = mp_State.m_HostID;
			SettingsJson["UserGroupNameTransform"] = mp_pUniqueUserGroup->m_UserGroupNameTransform;

			if (fp_EnvironmentUsesRemoteStorage(*_pEnvironment))
			{
				if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_VM)
					SettingsJson["EnvironmentDataRoot"] = mcp_pEnvironmentDataRootVM;
				else
					SettingsJson["EnvironmentDataRoot"] = mcp_pEnvironmentDataRootContainer;
			}

			// Containers mount the agent directory read-only, so keep mutable state outside it. A VM agent installs its files inside the guest.
			if (bContainer)
				SettingsJson["EnvironmentStateRoot"] = CStr(mcp_pEnvironmentDataRootContainer) / "Agent";
			else if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
				SettingsJson["EnvironmentStateRoot"] = fp_GetEnvironmentStorageDirectory(*_pEnvironment) / "State";

			DeploymentSettings = SettingsJson.f_ToString();
		}

		CStr AgentDirectory = fp_GetEnvironmentAgentDirectory(*_pEnvironment);

		CStr Executable;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			Executable = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [Candidates = fg_Move(Candidates), AgentDirectory, DeploymentSettings, bContainer, _pError]() -> CStr
					{
						CStr Source;
						for (auto &Candidate : Candidates)
						{
							if (CFile::fs_FileExists(Candidate))
							{
								Source = Candidate;
								break;
							}
						}

						if (Source.f_IsEmpty())
							return {};

						CStr SourceDirectory = CFile::fs_GetPath(Source);
						CStr ExecutableName = CFile::fs_GetFile(Source);

						TCVector<CStr> Files;
						for (auto &File : {ExecutableName, CStr("MalterlibHelper"), CFile::fs_GetFileNoExt(ExecutableName) + "VersionInfo.json"})
						{
							if (CFile::fs_FileExists(SourceDirectory / File, EFileAttrib_File))
								Files.f_Insert(File);
						}

						CStr VersionName;
						try
						{
							CStr VersionData = DeploymentSettings;
							for (auto &File : Files)
								VersionData += "\n{}:{}:{}"_f << File << CFile::fs_GetFileSize(SourceDirectory / File) << CFile::fs_GetWriteTime(SourceDirectory / File).f_GetSeconds();

							VersionName = NCryptography::CHash_SHA256::fs_DigestFromData(VersionData.f_GetStr(), VersionData.f_GetLen()).f_GetString().f_Left(32);
						}
						catch (CException const &_Exception)
						{
							*_pError = "Failed to read the agent files in '{}': {}"_f << SourceDirectory << _Exception;
							return {};
						}

						CStr VersionDirectory = AgentDirectory / VersionName;
						CStr CurrentLink = AgentDirectory / "Current";

						// Make the agent directories readable and traversable by every account because the container runtime can access the
						// mount as its own user.
						EFileAttrib DirectoryAttributes
							= EFileAttrib_UnixAttributesValid
							| EFileAttrib_UserRead
							| EFileAttrib_UserWrite
							| EFileAttrib_UserExecute
							| EFileAttrib_GroupRead
							| EFileAttrib_GroupExecute
							| EFileAttrib_EveryoneRead
							| EFileAttrib_EveryoneExecute
						;

						CStr PreviousVersion;
						try
						{
							if (!CFile::fs_FileExists(AgentDirectory, EFileAttrib_Directory))
								CFile::fs_CreateDirectory(AgentDirectory);
							CFile::fs_SetAttributes(AgentDirectory, DirectoryAttributes);

							if (!CFile::fs_FileExists(VersionDirectory, EFileAttrib_Directory))
							{
								// A version directory becomes visible only after all of its files are ready.
								CStr NewDirectory = AgentDirectory / (".New." + VersionName);
								if (CFile::fs_FileExists(NewDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
									CFile::fs_DeleteDirectoryRecursive(NewDirectory);

								CFile::fs_CreateDirectory(NewDirectory);
								CFile::fs_SetAttributes(NewDirectory, DirectoryAttributes);

								for (auto &File : Files)
									CFile::fs_CopyFile(SourceDirectory / File, NewDirectory / File);

								CFile::fs_WriteStringToFile(NewDirectory / "AppManagerSettings.json", DeploymentSettings);

								CFile::fs_RenameFile(NewDirectory, VersionDirectory);
							}

							if (bContainer)
							{
								if (CFile::fs_FileExists(CurrentLink, EFileAttrib_Link))
									PreviousVersion = CFile::fs_GetFile(CFile::fs_ResolveSymbolicLink(CurrentLink));

								if (PreviousVersion != VersionName)
								{
									CStr NewLink = AgentDirectory / ".NewCurrent";
									if (CFile::fs_FileExists(NewLink, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
										CFile::fs_DeleteFile(NewLink);

									CFile::fs_CreateSymbolicLink(VersionName, NewLink, EFileAttrib_Directory, ESymbolicLinkFlag_Relative);
									CFile::fs_AtomicReplaceFile(NewLink, CurrentLink);
								}
							}
						}
						catch (CException const &_Exception)
						{
							*_pError = "Failed to install the agent files in '{}': {}"_f << AgentDirectory << _Exception;
							return {};
						}

						// A container can keep using the old agent files until it restarts.
						for (auto &Entry : CFile::fs_FindFiles(AgentDirectory / "*", EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link, false, false))
						{
							CStr Name = CFile::fs_GetFile(Entry);
							if (Name == VersionName || Name == PreviousVersion || Entry == CurrentLink)
								continue;

							try
							{
								if (CFile::fs_FileExists(Entry, EFileAttrib_Link) || !CFile::fs_FileExists(Entry, EFileAttrib_Directory))
									CFile::fs_DeleteFile(Entry);
								else
									CFile::fs_DeleteDirectoryRecursive(Entry);
							}
							catch (CException const &_Exception)
							{
								DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to delete the old agent files '{}': {}", Entry, _Exception);
							}
						}

						return VersionDirectory / ExecutableName;
					}
				)
			;
		}

		if (Executable.f_IsEmpty() && _pError->f_IsEmpty())
			*_pError = "Found no agent executable for environment '{}'"_f << _pEnvironment->m_Name;

		co_return Executable;
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::fp_FindEnvironmentAgentApplication(CEnvironment const &_Environment)
	{
		return fp_FindAgentApplication(_Environment.m_Settings.m_AgentApplication);
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::fp_FindAgentApplication(CStr const &_AgentApplication)
	{
		// A SelfUpdate.<Platform> entry must be an agent distribution for that platform or the host's self-update source. Administrators don't
		// give that name to other applications.
		auto *pFindApplication = mp_Applications.f_FindEqual(_AgentApplication);
		if
		(
			pFindApplication
			&& (!_AgentApplication.f_StartsWith("SelfUpdate.") || (*pFindApplication)->m_Settings.m_bSelfUpdateSource || !(*pFindApplication)->f_AgentDistributionPlatform().f_IsEmpty())
		)
		{
			return *pFindApplication;
		}

		// The host-platform alias can use the self-update source with permission to access the alias alone, like the default agent.
		if (_AgentApplication == CStr("SelfUpdate.{}"_f << DMalterlibCloudPlatform))
		{
			for (auto &pApplication : mp_Applications)
			{
				if (pApplication->m_Settings.m_bSelfUpdateSource && !pApplication->m_bDeleted)
					return pApplication;
			}
		}

		return {};
	}

	// Installs and updates use the agent to reach application files in container and VM storage. Local environments use host application
	// directories.
	bool CAppManagerActor::fp_EnvironmentUsesRemoteStorage(CEnvironment const &_Environment)
	{
		return _Environment.m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local;
	}

	// A VM image bundle contains a writable guest disk and can be used by only one environment.
	CStr CAppManagerActor::fp_FindEnvironmentSharingVMImage(CStr const &_Name, CEnvironmentSettings const &_Settings)
	{
		if (_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM)
			return {};

		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Name == _Name || pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM)
				continue;

			// Compare image names case-insensitively within the same configured parent application because bundle directories can be on a
			// case-insensitive filesystem.
			if (pEnvironment->m_Settings.m_VMImage.f_CmpNoCase(_Settings.m_VMImage) == 0 && pEnvironment->m_Settings.m_ParentApplication == _Settings.m_ParentApplication)
				return pEnvironment->m_Name;
		}

		return {};
	}

	// Application names that differ only by case can share a directory on some guest filesystems.
	CStr CAppManagerActor::fp_FindApplicationSharingEnvironmentStorage(CStr const &_Name, CApplicationSettings const &_Settings)
	{
		auto pEnvironment = fp_LaunchEnvironmentRemoteStorage(_Settings.m_LaunchEnvironment);
		if (!pEnvironment)
			return {};

		// Include pending adds because they can stage files before entering the application list.
		for (auto *pApplications : {&mp_Applications, &mp_AddingApplicationsInStorage})
		{
			for (auto &pApplication : *pApplications)
			{
				if (pApplication->m_Name != _Name && pApplication->m_Name.f_CmpNoCase(_Name) == 0 && fp_ApplicationRemoteStorageEnvironment(*pApplication) == pEnvironment)
					return pApplication->m_Name;
			}
		}

		return {};
	}

	// Environment storage is flat. A child application's files cannot reside under its parent's directory.
	CStr CAppManagerActor::fp_CheckParentApplicationStorage(CApplicationSettings const &_Settings)
	{
		if (_Settings.m_ParentApplication.f_IsEmpty())
			return {};

		if (fp_LaunchEnvironmentRemoteStorage(_Settings.m_LaunchEnvironment))
			return "Applications in environment-managed storage cannot have a parent application";

		if (auto *pParent = mp_Applications.f_FindEqual(_Settings.m_ParentApplication); pParent && fp_ApplicationRemoteStorageEnvironment(**pParent))
			return fg_Format("Parent application '{}' keeps its files in environment-managed storage", _Settings.m_ParentApplication);

		return {};
	}

	auto CAppManagerActor::fp_ApplicationRemoteStorageEnvironment(CApplication const &_Application) -> TCSharedPointer<CEnvironment>
	{
		return fp_LaunchEnvironmentRemoteStorage(_Application.m_Settings.m_LaunchEnvironment);
	}

	auto CAppManagerActor::fp_LaunchEnvironmentRemoteStorage(CStr const &_LaunchEnvironment) -> TCSharedPointer<CEnvironment>
	{
		if (_LaunchEnvironment.f_IsEmpty())
			return {};

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_LaunchEnvironment);
		if (!pFindEnvironment)
			return {};

		if (!fp_EnvironmentUsesRemoteStorage(**pFindEnvironment))
			return {};

		return *pFindEnvironment;
	}

	TCFuture<void> CAppManagerActor::fp_RemoveApplicationEnvironmentStorage(TCSharedPointer<CApplication> _pApplication)
	{
		auto pEnvironment = fp_ApplicationRemoteStorageEnvironment(*_pApplication);
		if (!pEnvironment)
			co_return {};

		// Ask the agent to remove storage even if the install may never have reached it. Removal can start a manually stopped environment, which
		// fp_StopEnvironmentAfterStorageRemoval stops again.
		++pEnvironment->m_nStorageRemovals;
		auto StorageRemoval = g_OnScopeExit / [pEnvironment]
			{
				--pEnvironment->m_nStorageRemovals;
			}
		;

		++_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [_pApplication]
			{
				--_pApplication->m_nGuestWaits;
			}
		;

		auto StartResult = co_await fp_EnsureEnvironmentStarted(pEnvironment, EEnvironmentStart::mc_EvenIfStoppedManually).f_Wrap();

		TCAsyncResult<void> Result;
		if (!StartResult)
			Result.f_SetException(StartResult.f_GetException());
		else if (pEnvironment->m_AgentInterface)
		{
			Result = co_await pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_RemoveApplicationStorage)
				(fg_TempCopy(_pApplication->m_Name))
				.f_Timeout(600.0, "Timed out removing the application storage in the environment")
				.f_Wrap()
			;
		}
		else
			Result.f_SetException(DMibErrorInstance("The agent of environment '{}' disconnected"_f << pEnvironment->m_Name));

		if (!Result)
			co_return Result.f_GetException();

		co_return {};
	}

	// The last storage removal stops an environment that was stopped manually again, unless a stop, an explicit start or a window session took
	// over. _nExplicitStarts is the explicit start count of the environment before the removal started. The stop waits for guest work, so
	// application removal saves its state before it calls this.
	TCFuture<void> CAppManagerActor::fp_StopEnvironmentAfterStorageRemoval(TCSharedPointer<CEnvironment> _pEnvironment, umint _nExplicitStarts)
	{
		auto pEnvironment = fg_Move(_pEnvironment);
		umint nExplicitStarts = _nExplicitStarts;

		// A manually stopped VM can still be running in its window session.
		auto fLastRemovalInStoppedEnvironment = [&]
			{
				return pEnvironment->m_nStorageRemovals == 0
					&& pEnvironment->m_bStoppedManually
					&& pEnvironment->m_nExplicitStarts == nExplicitStarts
					&& !pEnvironment->m_bDeleted
					&& !pEnvironment->m_bStopping
					&& !pEnvironment->m_bWindowOpen
					&& (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting)
				;
			}
		;

		if (fLastRemovalInStoppedEnvironment())
		{
			auto CheckDestroy = co_await f_CheckDestroyedOnResume();

			// The configuration wait and the update wait share one guest deadline.
			fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;

			// The agent may still be installing packages from its startup configuration. Its installations need update admission, so close
			// admission only after the configuration.
			co_await fp_WaitForPendingAgentConfigurations(pEnvironment, GuestDeferralsEnd).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "The environment agent configuration failed before the stop after removing the application storage")
			;

			// The agent of the started environment receives the automatic patch settings. Refuse new OS updates and let an admitted one finish
			// within the guest deferral limit, because the stop would interrupt it. Closed update admission would still admit the updates of
			// operations in progress, such as this removal, so guest work is closed: no work left before the stop needs a fresh update.
			// An explicit start reopens the guest work at once, since this removal no longer stops the environment then.
			++pEnvironment->m_nStoppedGuestWorkClosed;
			auto ReopenGuestWork = g_OnScopeExit / [pEnvironment]
				{
					--pEnvironment->m_nStoppedGuestWorkClosed;
				}
			;

			while (fLastRemovalInStoppedEnvironment() && pEnvironment->f_AgentUpdateDefersStop(GuestDeferralsEnd))
				co_await fg_Timeout(1.0);

			// Check whether this is still the last removal because another can start while configuration or an update is suspended.
			if (fLastRemovalInStoppedEnvironment())
			{
				// The data is deleted either way. A runtime that fails to stop the container or VM is a host problem, so the removal only logs it.
				co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop the environment after removing the application storage")
				;
			}
		}

		co_return {};
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::fp_GetEnvironmentParentApplication(CEnvironment const &_Environment)
	{
		if (_Environment.m_Settings.m_ParentApplication.f_IsEmpty())
			return {};

		auto *pFindApplication = mp_Applications.f_FindEqual(_Environment.m_Settings.m_ParentApplication);
		if (!pFindApplication)
			return {};

		return *pFindApplication;
	}

	CStr CAppManagerActor::fp_GetEnvironmentStorageDirectory(CEnvironment const &_Environment)
	{
		if (auto pParentApplication = fp_GetEnvironmentParentApplication(_Environment))
			return fg_Format("{}/{}/{}", pParentApplication->f_GetDirectory(), mcp_pEnvironmentStorageDirectory, _Environment.m_Name);

		return fg_Format("{}/{}/{}", mp_State.m_RootDirectory, mcp_pEnvironmentStorageDirectory, _Environment.m_Name);
	}

	// Only the host writes these agent files. Containers mount them read-only.
	CStr CAppManagerActor::fp_GetEnvironmentAgentDirectory(CEnvironment const &_Environment)
	{
		return fp_GetEnvironmentStorageDirectory(_Environment) / "Agent";
	}

	// The host manages storage entries in this directory. The environment writes application data through the mounted storage.
	CStr CAppManagerActor::fp_GetEnvironmentDataDirectory(CEnvironment const &_Environment)
	{
		return fp_GetEnvironmentStorageDirectory(_Environment) / "Data";
	}

	// Runs a step of a removal that deletes the data of the environment. m_bDataRemovalStarted, which refuses the starts of the environment until
	// a removal finishes, is saved right before the step begins, so a removal that fails before then keeps the environment startable with its
	// data. _fDelete starts the step and returns whether it began deleting. It is called in the actor turn of the last shutdown check, as
	// shutdown refuses the launches and deletions that start after it began, so the guard is never left saved for a step that shutdown refused.
	// Returns false when shutdown keeps the step from beginning or the step began no deletion, and the guard that this call set is then cleared.
	// A guard from an earlier step or removal stays, as does the guard of a step that fails, which can have deleted part of the data.
	TCFuture<bool> CAppManagerActor::fp_RunEnvironmentDataDeletion(TCSharedPointer<CEnvironment> _pEnvironment, TCFunctionMovable<TCFuture<bool> ()> _fDelete)
	{
		auto fDeletionRefused = [this]
			{
				return mp_State.m_bStoppingApp || mp_bStoppingApp || mp_bLaunchesEndedAtShutdown;
			}
		;

		if (fDeletionRefused())
			co_return false;

		bool bSetGuard = !_pEnvironment->m_bDataRemovalStarted;
		if (bSetGuard)
		{
			_pEnvironment->m_bDataRemovalStarted = true;

			// Nothing was deleted, so a failed save leaves the environment startable
			auto SaveResult = co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap();
			if (!SaveResult)
			{
				_pEnvironment->m_bDataRemovalStarted = false;
				co_return DMibErrorInstance("Failed to save environment state: {}"_f << SaveResult.f_GetExceptionStr());
			}
		}

		bool bDeleted = false;
		if (!fDeletionRefused())
			bDeleted = co_await _fDelete();

		if (bDeleted || !bSetGuard)
			co_return bDeleted;

		_pEnvironment->m_bDataRemovalStarted = false;
		co_await (fp_UpdateEnvironmentJson(_pEnvironment) % "Failed to save environment state");

		co_return false;
	}

	// Deletes host storage after the environment stops. Other environments can keep the Colima VM running and its data share writable, so delete
	// that share beneath the storage directory without following links. The remaining paths are host-written and are deleted the same way.
	// Shutdown that comes before the first entry is deleted keeps the deletion from beginning, and then this returns false and the data is kept.
	// It also returns false when there is no storage, as for an environment that never started, since nothing is deleted then.
	// Shutdown ends a deletion that has begun before its next entry. The removal has recorded m_bDataRemovalStarted by then, so a removal run
	// again finishes the deletion. Windows has no CFileBeneath, so there the whole storage is deleted in one call that runs to its end.
	TCFuture<bool> CAppManagerActor::fp_DeleteEnvironmentStorage(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (mp_bStoppingApp || mp_State.m_bStoppingApp)
			co_return false;

		CStr StorageDirectory = fp_GetEnvironmentStorageDirectory(*_pEnvironment);

		auto BlockingActorCheckout = fg_BlockingActor();

		co_return co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [StorageDirectory, pAbort = mp_pAbortFileReplacements]() -> bool
					{
						if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
							return false;

						if (!CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
							return false;

						// fCheckAbort runs before each deletion, so nothing is deleted until a check passes
						bool bCheckPassed = false;
						bool bAbortedBeforeDeletion = false;
						auto fCheckAbort = [&]
							{
								if (!pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
								{
									bCheckPassed = true;
									return;
								}

								bAbortedBeforeDeletion = !bCheckPassed;
								DMibError
									(
										"The AppManager is stopping, so the application data can be partly deleted. Remove the environment again with "
										"--delete-application-data to finish deleting it."
									)
								;
							}
						;

						try
						{
#ifndef DPlatformFamily_Windows
							if (CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory))
							{
								for (auto &Entry : CFileBeneath::fs_ListDirectory(StorageDirectory, ""))
									CFileBeneath::fs_DeleteRecursive(StorageDirectory, Entry.m_Name, fCheckAbort);
							}
#endif
							fCheckAbort();
						}
						catch (NException::CException const &)
						{
							if (bAbortedBeforeDeletion)
								return false;

							throw;
						}

						if (CFile::fs_FileExists(StorageDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
							CFile::fs_DeleteDirectoryRecursive(StorageDirectory);

						return true;
					}
				)
				% "Failed to delete the environment storage"
			)
		;
	}

	bool CAppManagerActor::fp_EnvironmentStorageReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity)
	{
		if (_Environment.m_Settings.m_ParentApplication.f_IsEmpty())
			return true;

		auto pParentApplication = fp_GetEnvironmentParentApplication(_Environment);
		if (!pParentApplication)
		{
			o_Error = fg_Format("Parent application '{}' does not exist", _Environment.m_Settings.m_ParentApplication);
			o_Severity = CAppManagerInterface::EStatusSeverity_Error;
			return false;
		}

		if (pParentApplication->f_NeedsEncryption() && (!pParentApplication->f_EncryptionOpened() || pParentApplication->f_EncryptionClosing()))
		{
			o_Error = "Parent application encryption not yet opened";
			o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
			return false;
		}

		return true;
	}

	// Never stage under a closed encrypted parent. Staging would reach the unencrypted mount point and cleanup would lose access once the
	// storage opens.
	CStr CAppManagerActor::fp_CheckEnvironmentStagingStorage(CEnvironment const &_Environment)
	{
		CStr Error;
		CAppManagerInterface::EStatusSeverity Severity;
		if (!fp_EnvironmentStorageReady(_Environment, Error, Severity))
			return "The storage of environment '{}' is unavailable: {}"_f << _Environment.m_Name << Error;

		return {};
	}

	bool fg_AppManager_PathsOverlap(CStr const &_Left, CStr const &_Right)
	{
		return _Left == _Right || _Left.f_StartsWith(_Right + "/") || _Right.f_StartsWith(_Left + "/");
	}

	// Bind-mounting closed encrypted storage exposes the unencrypted mount point. Require all configured mounts to be ready before starting. A
	// stopped container with a different mount list will be recreated from its new fingerprint.
	// _pOpeningEncryption is a root application whose launch opens its encryption before it starts the environment. The mounts in its storage
	// and in the storage of its children don't wait, and the start of the environment checks the mounts again. Extra mounts into the storage of
	// another encrypted root application are not supported: such an environment waits until that application is launched.
	auto CAppManagerActor::fp_EnvironmentMountsReady
		(
			CEnvironment const &_Environment
			, CStr &o_Error
			, CAppManagerInterface::EStatusSeverity &o_Severity
			, CApplication const *_pOpeningEncryption
		)
		-> bool
	{
		if (_Environment.m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Container)
			return true;

		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (!Application.f_NeedsEncryption() || (Application.f_EncryptionOpened() && !Application.f_EncryptionClosing()))
				continue;

			CApplication const *pRootApplication = Application.f_IsChildApp() ? Application.m_pParentApplication : &Application;
			if (_pOpeningEncryption && pRootApplication == _pOpeningEncryption)
				continue;

			CStr Directory = Application.f_GetDirectory();
			CStr const *pMount = nullptr;

			for (auto &Mount : _Environment.m_Settings.m_ContainerExtraMounts)
			{
				auto &HostPath = _Environment.m_Settings.m_ContainerExtraMounts.fs_GetKey(Mount);
				if (fg_AppManager_PathsOverlap(HostPath, Directory))
					pMount = &HostPath;
			}

			if (pMount)
			{
				o_Error = "Mount '{}' is in the storage of application '{}', whose encryption is not open"_f << *pMount << Application.m_Name;
				o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
				return false;
			}
		}

		return true;
	}

	// A settings batch that stopped the environment starts it itself once it stopped the others, since a start before applies the new settings of
	// the shared VM while the batch still stops environments. Automatic starts of the other environments in the Colima VM, as after their
	// failed-start delay, wait until a --colima-settings batch ended for the same reason, and the end of the batch updates the dependencies.
	bool CAppManagerActor::fp_EnvironmentWaitsForSettingsRestart(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		return _pEnvironment->m_bSettingsRestartPending || (mp_nColimaSettingsBatches && fp_UseOwnColimaSystem(_pEnvironment));
	}

	// Starts the autostart environments that don't run, so an autostart environment runs until it is stopped with --environment-stop: once its
	// parent storage or extra mounts become available, after its failed-start delay, and after its agent disconnected, also when a guest without
	// applications shut itself down. Environments that wait for a settings restart (fp_EnvironmentWaitsForSettingsRestart) are left to it.
	void CAppManagerActor::fp_AutoStartEnvironments()
	{
		if (mp_bEnvironmentAgent)
			return;

		for (auto &pEnvironment : mp_Environments)
		{
			auto &Environment = *pEnvironment;
			if (!Environment.m_Settings.m_bAutoStart || Environment.m_bStoppedManually)
				continue;

			if (Environment.f_IsStarted() || Environment.m_bStarting || Environment.m_bStopping || Environment.m_nAutoStartDelays || fp_EnvironmentWaitsForSettingsRestart(pEnvironment))
				continue;

			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!fp_EnvironmentStorageReady(Environment, Error, Severity) || !fp_EnvironmentMountsReady(Environment, Error, Severity))
			{
				if (Environment.m_Status != Error)
					Environment.f_SetStatus(Error, Severity);
				continue;
			}

			fp_EnsureEnvironmentStarted(pEnvironment) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to auto-start environment");
		}
	}

	// Assigning an application to an environment allows code to run there, so it requires access to the environment as well.
	TCFuture<void> CAppManagerActor::fp_CheckEnvironmentAccess(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Launch application in environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied accessing environment" % Auditor
			)
		;

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Application launch environment, environment name)", Permissions["Environment"]);

		co_return {};
	}

	// Settings that restart environments require access to each environment they restart.
	TCFuture<void> CAppManagerActor::fp_CheckEnvironmentRestartAccess(TCVector<CStr> _Names, CStr _Description, CCallingHostInfo _CallingHostInfo)
	{
		if (_Names.f_IsEmpty())
			co_return {};

		auto Auditor = f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
		for (auto &Name : _Names)
		{
			Permissions[Name] =
				{
					CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", Name)}.f_Description("Access environment {} in AppManager"_f << Name)
				}
			;
		}

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions(_Description, Permissions, _CallingHostInfo) % "Permission denied accessing environment" % Auditor
			)
		;

		for (auto &Name : _Names)
		{
			if (!HasPermissions[Name])
				co_return Auditor.f_AccessDenied("(Restart environment to apply settings, environment name)", Permissions[Name]);
		}

		co_return {};
	}

	// Returns false if the client is already disconnected, or delivery fails or doesn't end within 10 seconds, as to a paused terminal or a full
	// output pipe. Logs that output while the command continues, so a settings batch, which holds back the starts and updates of the Colima
	// environments, doesn't wait for a slow client. Pass the returned connection state to later calls.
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

	// Attempts to stop each environment in _Environments before starting any because the first start applies their shared settings. Attempts to restart each
	// successfully stopped environment unless it was removed or manually stopped. Reports failures and returns the exit status. Client
	// disconnection does not cancel the batch.
	auto CAppManagerActor::fp_RestartEnvironmentsForSettings
		(
			TCVector<TCSharedPointer<CEnvironment>> _Environments
			, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine
			, bool _bConnected
		)
		-> TCFuture<uint32>
	{
		uint32 Status = 0;
		bool bConnected = _bConnected;
		TCVector<TCSharedPointer<CEnvironment>> Stopped;

		// Recheck dependencies on batch exit, including after a failed restart, so automatic launches held during environment stops can proceed.
		auto UpdateDependencies = g_OnScopeExit / [this, bEnvironments = !_Environments.f_IsEmpty()]
			{
				if (bEnvironments && !mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;

		// The environments stopped first stay down until the last one stopped, so the idle waits of all environments share one guest deadline, which
		// closes the file applies of all of them until the stops below have begun.
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		for (auto &pEnvironment : _Environments)
			pFileApplyClosure->f_AddEnvironment(pEnvironment);

		for (auto &pEnvironment : _Environments)
		{
			bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Stopping environment '{}'\n"_f << pEnvironment->m_Name, false);

			auto StopResult = co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure).f_Wrap();
			if (StopResult)
			{
				// Close update admission so the stop cannot interrupt a newly admitted update. The idle wait's result resumes this coroutine
				// through the actor queue, where an update can be admitted first, so wait again with admission closed. Admission reopens before
				// the restart.
				++pEnvironment->m_nUpdateAdmissionClosed;
				auto ReopenUpdateAdmission = g_OnScopeExit / [pEnvironment]
					{
						--pEnvironment->m_nUpdateAdmissionClosed;
					}
				;

				// The environment is reserved for the restart of the batch before the last idle wait, which drains the updates already admitted,
				// so neither an automatic update admitted after it nor a dependency pass that runs as the stop ends starts it with the new
				// settings of the shared VM while the batch still stops other environments
				pEnvironment->m_bSettingsRestartPending = true;

				StopResult = co_await fp_WaitForEnvironmentIdle(pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure).f_Wrap();

				// The VM of a window session that opened during the waits stays with its client, which starts the environment again when it
				// closes.
				if (StopResult && pEnvironment->m_bWindowOpen)
				{
					// The running VM admits updates again before the progress is written, which a slow client can hold up
					ReopenUpdateAdmission();
					pEnvironment->m_bSettingsRestartPending = false;
					pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
					bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which is open in a window\n"_f << pEnvironment->m_Name, false);
					continue;
				}

				// The stop of a removed environment can reach an environment added again under its name, whose container has the same name
				if (StopResult && pEnvironment->m_bDeleted)
				{
					pEnvironment->m_bSettingsRestartPending = false;
					pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
					bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which was removed\n"_f << pEnvironment->m_Name, false);
					continue;
				}

				if (StopResult)
					StopResult = co_await fp_StopEnvironmentInternal(pEnvironment).f_Wrap();

				if (!StopResult)
					pEnvironment->m_bSettingsRestartPending = false;
			}

			if (!StopResult)
			{
				pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
				bConnected = co_await fp_CommandLineProgress
					(
						_pCommandLine
						, bConnected
						, "Failed to stop environment '{}': {}\n"_f << pEnvironment->m_Name << StopResult.f_GetExceptionStr()
						, true
					)
				;
				Status = 1;
				continue;
			}

			// A window session that opens before the restart loop reaches the environment restarts it when the window closes.
			pEnvironment->m_bSettingsRestartPending = true;
			Stopped.f_Insert(pEnvironment);

			// The environment has no guest work left once it stopped, so the deadline of the batch doesn't refuse the guest work of a start before
			// the batch's own, as an --environment-start while the batch stops the others.
			pFileApplyClosure->f_RemoveEnvironment(pEnvironment);
		}

		pFileApplyClosure.f_Clear();

		// An overlapping batch can set the flag again on environments this batch has already handled, so only the unhandled ones are cleared.
		umint nHandled = 0;
		auto ClearRestartPending = g_OnScopeExit / [&Stopped, &nHandled]
			{
				for (umint iEnvironment = nHandled; iEnvironment < Stopped.f_GetLen(); ++iEnvironment)
					Stopped[iEnvironment]->m_bSettingsRestartPending = false;
			}
		;

		for (auto &pEnvironment : Stopped)
		{
			// The flag and the checks below are handled with no suspension before the start, so a window session that opens while progress is
			// written restarts the environment when it closes. The start is reported once it has begun.
			pEnvironment->m_bSettingsRestartPending = false;
			++nHandled;

			// A manual stop or removal can supersede the restart while stops are suspended.
			if (pEnvironment->m_bDeleted || pEnvironment->m_bStoppedManually)
			{
				bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which was removed or stopped manually\n"_f << pEnvironment->m_Name, false);
				continue;
			}

			// The VM of a window session stays with its client, which starts the environment again when it closes. A window session that opened
			// after the stop found the environment stopped, so it is told to restart it.
			if (pEnvironment->m_bWindowOpen)
			{
				pEnvironment->m_bRestartAfterWindow = true;
				bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Skipped environment '{}', which is open in a window\n"_f << pEnvironment->m_Name, false);
				continue;
			}

			auto StartFuture = fp_EnsureEnvironmentStarted(pEnvironment);
			bConnected = co_await fp_CommandLineProgress(_pCommandLine, bConnected, "Starting environment '{}'\n"_f << pEnvironment->m_Name, false);

			auto StartResult = co_await fg_Move(StartFuture).f_Wrap();
			if (!StartResult)
			{
				bConnected = co_await fp_CommandLineProgress
					(
						_pCommandLine
						, bConnected
						, "Failed to start environment '{}': {}\n"_f << pEnvironment->m_Name << StartResult.f_GetExceptionStr()
						, true
					)
				;
				Status = 1;
			}
		}

		co_return Status;
	}

	CStr CAppManagerActor::fsp_GetEnvironmentGuestPlatform(CAppManagerInterface::EEnvironmentType _Type)
	{
		CStr HostPlatform = DMalterlibCloudPlatform;
		CStr Architecture = HostPlatform.f_Extract(HostPlatform.f_FindReverse("-") + 1);

		if (_Type == CAppManagerInterface::EEnvironmentType_Container)
			return "Linux-{}"_f << Architecture;
		else if (_Type == CAppManagerInterface::EEnvironmentType_VM)
			return "macOS-{}"_f << Architecture;

		return HostPlatform;
	}

	// Returns why the environment refuses applications, or an empty string when it accepts them.
	CStr CAppManagerActor::fp_CheckEnvironmentAcceptsApplications(CStr const &_Name)
	{
		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			return "Launch environment '{}' does not exist. Add it with --environment-add."_f << _Name;

		if ((*pFindEnvironment)->m_bRemoving)
			return "Launch environment '{}' is being removed"_f << _Name;

		// An application that uses the environment, or a download into its storage, refuses the removal that finishes deleting its data.
		if ((*pFindEnvironment)->m_bDataRemovalStarted)
			return "A removal of launch environment '{}' deleted part of its data. Remove it again with --delete-application-data."_f << _Name;

		return {};
	}

	// VM guests reach the agent socket through the host-side virtio forwarder.
	bool CAppManagerActor::fp_EnvironmentUsesAgentSocket(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_VM)
			return true;

		return _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container
			&& fp_GetContainerRuntimeExecutable(_pEnvironment) != "container"
			&& !fp_UseOwnColimaSystem(_pEnvironment)
		;
	}

	CAppManagerEnvironmentSocketDirectory CAppManagerActor::fp_GetEnvironmentAgentSocketDirectory(CEnvironment const &_Environment)
	{
		return fg_AppManager_EnvironmentSocketDirectory
			(
				mp_State.m_RootDirectory
				, _Environment.m_Name
				, _Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container
				, CProcessLaunch::fs_GetElevation() == NProcess::EProcessElevation_IsRoot
			)
		;
	}

	CStr CAppManagerActor::fp_GetEnvironmentAgentSocketPath(CEnvironment const &_Environment)
	{
		return fp_GetEnvironmentAgentSocketDirectory(_Environment).m_SocketPath;
	}

	TCFuture<NWeb::NHTTP::CUrl> CAppManagerActor::fp_EnsureEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		bool bAppleContainer = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && fp_GetContainerRuntimeExecutable(_pEnvironment) == "container";
		bool bColima = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && fp_UseOwnColimaSystem(_pEnvironment);

		if (fp_EnvironmentUsesAgentSocket(_pEnvironment))
		{
#ifndef DPlatformFamily_Linux
			// Unix domain sockets cannot cross the VM boundary of Docker on other hosts.
			if (_pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_VM)
				co_return DMibErrorInstance("Docker environments need a Linux host. Use the AppleContainer or Colima container runtime.");
#endif
			// Mount the Docker listen directory so its agent can see the socket. A VM guest reaches it over virtio because its network cannot
			// reach the host.
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						g_Dispatch(BlockingActorCheckout)
						/ [SocketDirectory = fp_GetEnvironmentAgentSocketDirectory(*_pEnvironment)]()
						{
							fg_AppManager_PrepareEnvironmentSocketDirectory(SocketDirectory);
						}
						% "Failed to prepare the environment agent socket directory"
					)
				;
			}

			// The listen sets the mode on the staged socket without following links. Containers mount the directory read-only.
			NWeb::NHTTP::CUrl ListenUrl;
			if (!ListenUrl.f_Decode("wss://[UNIX(666):{}]/"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment)))
				co_return DMibErrorInstance("Failed to create the environment agent socket address");

			CDistributedActorTrustManager_Address Address;
			Address.m_URL = ListenUrl;

			if (!co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
			{
				co_await (mp_State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, Address, 0) % "Failed to add the environment agent listen");

				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Added listen '{}' for environment '{}'", ListenUrl.f_Encode(), _pEnvironment->m_Name);
			}

			co_return ListenUrl;
		}

		if (!bAppleContainer && !bColima)
			co_return mp_State.m_LocalAddress;

		// A runtime VM cannot use a host Unix socket. These guests connect to the host address on the shared network.
		CStr HostAddress;
		if (bColima)
		{
			// Lima exposes the host as host.lima.internal. Containers route through the Docker bridge and then the VM's outbound network.
			HostAddress = "192.168.5.2";
		}
		else
		{
			CStr Network = _pEnvironment->m_Settings.m_ContainerNetwork;
			if (Network.f_IsEmpty())
				Network = "default";

			CProcessLaunchActor::CSimpleLaunch SimpleLaunch
				(
					fp_BuildContainerCommandParams(_pEnvironment, fg_CreateVector<CStr>("network", "inspect", Network))
					, CProcessLaunchActor::ESimpleLaunchFlag_GenerateExceptionOnNonZeroExitCode
				)
			;
			SimpleLaunch.m_LogName = "AppleContainer/NetworkInspect";

			auto Result = co_await fp_LaunchShortCommand(SimpleLaunch).f_Wrap();
			if (!Result)
				co_return DMibErrorInstance("Failed to inspect container network '{}': {}"_f << Network << Result.f_GetExceptionStr());

			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the container network inspect output");

				CJsonOrdered Json = CJsonOrdered::fs_FromString(Result->f_GetStdOut());
				if (Json.f_IsArray())
				{
					for (auto &Item : Json.f_Array())
					{
						if (auto *pStatus = Item.f_GetMember("status"))
						{
							if (auto *pGateway = pStatus->f_GetMember("ipv4Gateway"))
								HostAddress = pGateway->f_AsString();
						}

						break;
					}
				}
			}

			if (HostAddress.f_IsEmpty())
				co_return DMibErrorInstance("Found no gateway address for container network '{}'"_f << Network);
		}

		for (aint Attempt = 0;; ++Attempt)
		{
			bool bNewPort = false;
			if (!_pEnvironment->m_ListenPort)
			{
				bNewPort = true;

				CStr Random = fg_RandomID();
				uint32 Seed = 0;
				ch8 const *pRandom = Random.f_GetStr();
				for (umint iChar = 0; iChar < Random.f_GetLen(); ++iChar)
					Seed = Seed * 31 + uint32(uint8(pRandom[iChar]));

				_pEnvironment->m_ListenPort = 20000 + Seed % 40000;
			}

			// Binding directly to the shared-network address would fail when the trust manager restores the listen before the network comes up.
			// Bind the wildcard address and give guests the shared-network address.
			NWeb::NHTTP::CUrl ListenUrl;
			if (!ListenUrl.f_Decode("wss://0.0.0.0:{}/"_f << _pEnvironment->m_ListenPort))
				co_return DMibErrorInstance("Failed to create the environment listen address");

			NWeb::NHTTP::CUrl AgentUrl;
			if (!AgentUrl.f_Decode("wss://{}:{}/"_f << HostAddress << _pEnvironment->m_ListenPort))
				co_return DMibErrorInstance("Failed to create the environment agent address for host '{}'"_f << HostAddress);

			// Environments on the same port share its listens until the last one releases the port. If no environment uses the port, an existing
			// listen belongs to another service.
			bool bEnvironmentPort = !bNewPort;
			for (auto &pEnvironment : mp_Environments)
			{
				if (pEnvironment != _pEnvironment && pEnvironment->m_ListenPort == _pEnvironment->m_ListenPort)
					bEnvironmentPort = true;
			}

			CDistributedActorTrustManager_Address DirectAddress;
			DirectAddress.m_URL = AgentUrl;

			CDistributedActorTrustManager_Address Address;
			Address.m_URL = ListenUrl;

			bool bHasDirectListen = co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, DirectAddress);
			bool bHasListen = co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address);

			if (!bEnvironmentPort && (bHasDirectListen || bHasListen))
			{
				if (Attempt == 2)
					co_return DMibErrorInstance("Failed to find a free port for the environment listen: '{}' is used by another listen"_f << ListenUrl.f_Encode());

				_pEnvironment->m_ListenPort = 0;
				continue;
			}

			// Drop the persisted direct listen so the trust manager does not restore it after restart.
			if (bHasDirectListen)
				co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RemoveListen, DirectAddress);

			if (bHasListen)
				co_return AgentUrl;

			auto AddResult = co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_AddListen, Address, 0).f_Wrap();
			if (AddResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Info
						, "Added listen '{}' for environment '{}' reached through '{}'"
						, ListenUrl.f_Encode()
						, _pEnvironment->m_Name
						, AgentUrl.f_Encode()
					)
				;

				co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save environment listen state");

				co_return AgentUrl;
			}

			if (Attempt == 2)
				co_return DMibErrorInstance("Failed to add environment listen '{}': {}"_f << ListenUrl.f_Encode() << AddResult.f_GetExceptionStr());

			// Retry a conflicting port with a different one because another service can take the chosen port.
			_pEnvironment->m_ListenPort = 0;
		}
	}

	TCFuture<void> CAppManagerActor::fp_RemoveEnvironmentListen(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		TCVector<CStr> ListenUrls;

		// Environments on the same port share one wildcard listen.
		if (_pEnvironment->m_ListenPort)
		{
			bool bShared = false;
			for (auto &pEnvironment : mp_Environments)
			{
				if (pEnvironment != _pEnvironment && pEnvironment->m_ListenPort == _pEnvironment->m_ListenPort)
					bShared = true;
			}

			if (!bShared)
				ListenUrls.f_Insert("wss://0.0.0.0:{}/"_f << _pEnvironment->m_ListenPort);
		}

		if (fp_EnvironmentUsesAgentSocket(_pEnvironment))
			ListenUrls.f_Insert("wss://[UNIX(666):{}]/"_f << fp_GetEnvironmentAgentSocketPath(*_pEnvironment));

		for (auto &ListenUrl : ListenUrls)
		{
			CDistributedActorTrustManager_Address Address;
			if (!Address.m_URL.f_Decode(ListenUrl))
				co_return DMibErrorInstance("Failed to decode the environment listen address '{}'"_f << ListenUrl);

			if (!co_await mp_State.m_TrustManager(&CDistributedActorTrustManager::f_HasListen, Address))
				continue;

			co_await (mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RemoveListen, Address) % "Failed to remove the environment listen");

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Removed listen '{}' of environment '{}'", ListenUrl, _pEnvironment->m_Name);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_EnsureEnvironmentStarted(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		// The registration of the agent comes before the start that runs checks that the agent is still connected, so a start that joins it waits
		// for its result, also once the registration made the environment count as started
		if (_pEnvironment->m_bStarting)
		{
			// The stop, removal or shutdown that aborts a start tears the environment down after it, so joining it can't start the environment.
			if (_pEnvironment->m_bStartAbortRequested)
				co_return DMibErrorInstance("The start of environment '{}' is being aborted"_f << _pEnvironment->m_Name);

			co_await _pEnvironment->m_OnStartFinished.f_Insert().f_Future();
			co_return {};
		}

		// The started state stays set until a stop finishes stopping the applications.
		if (_pEnvironment->f_IsStarted() && !_pEnvironment->m_bStopping && !_pEnvironment->m_nStopsWaitingForStart)
			co_return {};

		co_return co_await fp_StartEnvironmentInternal(_pEnvironment, _Start);
	}

	TCFuture<void> CAppManagerActor::fp_StartEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment, EEnvironmentStart _Start)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		for (;;)
		{
			if (_pEnvironment->m_bDeleted)
				co_return DMibErrorInstance("Environment has been deleted");

			if (_pEnvironment->m_bRemoving)
				co_return DMibErrorInstance("Environment is being removed");

			if (_pEnvironment->m_bDataRemovalStarted)
				co_return DMibErrorInstance("A removal of the environment deleted part of its data. Remove it again with --delete-application-data.");

			if (_pEnvironment->m_bReplacingContainerAfterPull)
				co_return DMibErrorInstance("Environment is being pulled");

			// A start after shutdown begins could outlive the AppManager's environment stop pass. Shutdown begins when the distributed app
			// prepares it, before the stop pass sets mp_bStoppingApp.
			if (mp_bStoppingApp || mp_State.m_bStoppingApp)
				co_return DMibErrorInstance("The AppManager is stopping");

			if (_pEnvironment->m_bStarting)
			{
				// The stop, removal or shutdown that aborts a start tears the environment down after it, so joining it can't start the environment.
				if (_pEnvironment->m_bStartAbortRequested)
					co_return DMibErrorInstance("The start of environment '{}' is being aborted"_f << _pEnvironment->m_Name);

				co_await _pEnvironment->m_OnStartFinished.f_Insert().f_Future();
				co_return {};
			}

			// A stop that waited for the start that ended runs once it resumes, also when a disconnect during that start requested it, so a new
			// start waits for it as for a stop in progress instead of being stopped by it.
			bool bStopping = _pEnvironment->m_bStopping || _pEnvironment->m_nStopsWaitingForStart;
			if (_pEnvironment->f_IsStarted() && !bStopping)
				co_return {};

			if (!bStopping)
				break;

			// The previous stop can still hold shared state, such as a guest image lock. Wait for teardown before starting another instance.
			(void)co_await _pEnvironment->m_OnStopFinished.f_Insert().f_Future().f_Wrap();
		}

		// Recheck the manual stop inside startup because it may arrive after the caller's check.
		if (_Start == EEnvironmentStart::mc_UnlessStoppedManually && _pEnvironment->m_bStoppedManually)
			co_return DMibErrorInstance("Environment '{}' was stopped. Start it with --environment-start."_f << _pEnvironment->m_Name);

		if (_pEnvironment->m_bWindowOpen)
			co_return DMibErrorInstance("Environment '{}' is open in a window"_f << _pEnvironment->m_Name);

		{
			CStr Error;
			CAppManagerInterface::EStatusSeverity Severity;
			if (!fp_EnvironmentStorageReady(*_pEnvironment, Error, Severity) || !fp_EnvironmentMountsReady(*_pEnvironment, Error, Severity))
			{
				_pEnvironment->f_SetStatus(Error, Severity);
				co_return DMibErrorInstance("Cannot start environment '{}': {}"_f << _pEnvironment->m_Name << Error);
			}
		}

		// Mark the start in progress before suspending so concurrent starts wait for it.
		_pEnvironment->m_bStarting = true;
		_pEnvironment->m_bStopping = false;

		// Kept until the start has ended and its cleanup below has run, so a Colima restart doesn't count the environment as starting.
		TCSharedPointer<COnScopeExitShared> pContainerSystemUse = fg_Construct();

		bool bConnected = false;
		CExceptionPointer pStartError; // Stays empty when the start ends without a result, as when the AppManager is destroyed.
		auto Cleanup = g_OnScopeExit / [&, _pEnvironment]
			{
				_pEnvironment->m_bStarting = false;
				_pEnvironment->m_bStartAbortRequested = false;
				auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
				for (auto &Promise : _pEnvironment->m_OnStartFinished)
					OnAgentConnected.f_Insert(fg_Move(Promise));
				_pEnvironment->m_OnStartFinished.f_Clear();

				for (auto &Promise : OnAgentConnected)
				{
					if (bConnected)
						Promise.f_SetResult();
					else if (pStartError)
						Promise.f_SetException(pStartError);
					else
						Promise.f_SetException(DMibErrorInstance("Environment '{}' failed to start"_f << _pEnvironment->m_Name));
				}
			}
		;

		auto StartResult = co_await fp_RunEnvironmentStart(_pEnvironment, pContainerSystemUse).f_Wrap();
		if (!StartResult)
		{
			pStartError = StartResult.f_GetException();
			co_return StartResult.f_GetException();
		}

		// The result of the start resumes this coroutine through the actor queue, where the agent can disconnect or an abort be requested, so the
		// check runs again in the turn that resolves the joined starts.
		if (auto pException = fp_CheckEnvironmentStartStillConnected(_pEnvironment))
		{
			pStartError = pException;
			co_return pException;
		}

		bConnected = true;

		co_return {};
	}

	// The disconnect of an agent leaves teardown and retry to the start that runs, so an agent that registered and disconnected before the start
	// resumed fails the start, which then stops the environment and retries as after any failed start. An abort fails the start also when the
	// agent is connected, as the stop, removal or shutdown that requested it tears the environment down.
	CExceptionPointer CAppManagerActor::fp_CheckEnvironmentStartStillConnected(TCSharedPointer<CEnvironment> const &_pEnvironment)
	{
		if (_pEnvironment->m_bDeleted || _pEnvironment->m_bRemoving || _pEnvironment->m_bStartAbortRequested || _pEnvironment->m_bStopping || mp_bStoppingApp)
			return DMibErrorInstance("The start of environment '{}' was aborted"_f << _pEnvironment->m_Name).f_ExceptionPointer();

		if (_pEnvironment->f_IsStarted())
			return nullptr;

		_pEnvironment->f_SetStatus("Agent disconnected during startup", CAppManagerInterface::EStatusSeverity_Error);
		fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its agent disconnected during startup");

		return DMibErrorInstance("The agent of environment '{}' disconnected during startup"_f << _pEnvironment->m_Name).f_ExceptionPointer();
	}

	// Runs the start that fp_StartEnvironmentInternal marked in progress, which resolves the starts that joined it with the result. Sets
	// *_pContainerSystemUse to the use of the container system that the environment starts in.
	TCFuture<void> CAppManagerActor::fp_RunEnvironmentStart(TCSharedPointer<CEnvironment> _pEnvironment, TCSharedPointer<COnScopeExitShared> _pContainerSystemUse)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		bool bContainer = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container;
		bool bVM = _pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_VM;

		if (bVM)
		{
			co_await fp_StartEnvironmentVM(_pEnvironment);

			if (auto pException = fp_CheckEnvironmentStartStillConnected(_pEnvironment))
				co_return pException;

			co_return {};
		}

		// Check for a requested abort after each suspension. An image pull already in progress must finish.
		auto fCheckAbort = [&]() -> CExceptionPointer
			{
				if (_pEnvironment->m_bDeleted)
					return DMibErrorInstance("Environment has been deleted").f_ExceptionPointer();

				if (_pEnvironment->m_bRemoving || _pEnvironment->m_bStartAbortRequested || mp_bStoppingApp)
					return DMibErrorInstance("The start of environment '{}' was aborted"_f << _pEnvironment->m_Name).f_ExceptionPointer();

				return nullptr;
			}
		;

		_pEnvironment->f_SetStatus("Starting", CAppManagerInterface::EStatusSeverity_Warning);

		CStr AgentWorkingDirectory;
		CStr LaunchExecutable;
		TCVector<CStr> LaunchParameters = {"--daemon-run-standalone", "--log-to-stderr"};
		NWeb::NHTTP::CUrl AgentAddress = mp_State.m_LocalAddress;

		// Keep the agent launch outside the cancellation scope so startup can save its subscription before checking for an abort, or destroy the
		// launch actor if the call fails.
		{
			auto OnResume = co_await fg_OnResume
				(
					[&]() -> CExceptionPointer
					{
						return fCheckAbort();
					}
				)
			;

			TCSharedPointer<CStr> pError = fg_Construct();
			CStr AgentExecutable = co_await fp_GetEnvironmentAgentExecutable(_pEnvironment, pError);

			if (AgentExecutable.f_IsEmpty())
			{
				_pEnvironment->f_SetStatus(*pError, CAppManagerInterface::EStatusSeverity_Error);
				co_return DMibErrorInstance(*pError);
			}

			// A Local agent keeps its state beside the agent directory. The container runtime client runs in the environment storage.
			AgentWorkingDirectory = bContainer ? fp_GetEnvironmentStorageDirectory(*_pEnvironment) : fp_GetEnvironmentStorageDirectory(*_pEnvironment) / "State";

			{
				auto BlockingActorCheckout = fg_BlockingActor();

				co_await
					(
						(
							g_Dispatch(BlockingActorCheckout) / [AgentWorkingDirectory]()
							{
								CFile::fs_CreateDirectory(AgentWorkingDirectory);
							}
						)
						% "Failed to create environment agent working directory"
					)
				;
			}

			_pEnvironment->m_LaunchID = fg_RandomID();

			LaunchExecutable = AgentExecutable;

			if (bContainer)
			{
				{
					auto Result = co_await fp_EnsureContainerSystem(_pEnvironment).f_Wrap();
					if (!Result)
					{
						_pEnvironment->f_SetStatus(Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
						co_return Result.f_GetException();
					}

					*_pContainerSystemUse = fg_Move(*Result);
				}

				// Colima must mount the backing image inside its VM before the container bind-mounts it.
				{
					auto Result = co_await fp_EnsureEnvironmentDataVolume(_pEnvironment).f_Wrap();
					if (!Result)
					{
						_pEnvironment->f_SetStatus(Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
						co_return Result.f_GetException();
					}
				}

				{
					auto Result = co_await fp_EnsureEnvironmentListen(_pEnvironment).f_Wrap();
					if (!Result)
					{
						_pEnvironment->f_SetStatus(Result.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
						co_return Result.f_GetException();
					}

					AgentAddress = *Result;
				}

				LaunchExecutable = fp_GetContainerRuntimeExecutable(_pEnvironment);
				CStr LaunchError;
				CAppManagerContainerLaunch ContainerLaunch = fp_BuildEnvironmentContainerLaunch(_pEnvironment, CFile::fs_GetFile(AgentExecutable), LaunchError);
				if (!LaunchError.f_IsEmpty())
				{
					_pEnvironment->f_SetStatus(LaunchError, CAppManagerInterface::EStatusSeverity_Error);
					co_return DMibErrorInstance(LaunchError);
				}

				TCVector<CStr> RunArguments = fg_AppManager_BuildContainerRunArguments(ContainerLaunch);

				// A reused container retains its creation-time process environment. Changes to the agent address or host ID require recreation.
				// The generated host name is excluded from the fingerprint and applies only at the next creation. Extra runtime arguments still
				// contribute to the fingerprint.
				CStr FingerprintData = LaunchExecutable;
				{
					auto FingerprintLaunch = ContainerLaunch;
					FingerprintLaunch.m_Hostname.f_Clear();
					for (auto &Argument : fg_AppManager_BuildContainerRunArguments(FingerprintLaunch))
						FingerprintData += "\n" + Argument;
				}
				FingerprintData += "\n" + AgentAddress.f_Encode();
				FingerprintData += "\n" + mp_State.m_HostID;
				CStr Fingerprint = NCryptography::CHash_SHA256::fs_DigestFromData(FingerprintData.f_GetStr(), FingerprintData.f_GetLen()).f_GetString();

				bool bReuse
					= Fingerprint == _pEnvironment->m_ContainerFingerprint && !_pEnvironment->m_ContainerLaunchID.f_IsEmpty() && co_await fp_EnvironmentContainerExists(_pEnvironment)
				;

				if (bReuse)
				{
					// Attach the client when starting a reused container because the ticket handshake uses its standard streams.
					auto StopResult = co_await fp_StopEnvironmentContainer(_pEnvironment).f_Wrap();
					if (!StopResult)
					{
						_pEnvironment->f_SetStatus("Failed to stop the container before starting it: {}"_f << StopResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
						co_return StopResult.f_GetException();
					}

					LaunchParameters = fg_CreateVector<CStr>("start", "--attach", "--interactive", fp_GetContainerName(_pEnvironment));
				}
				else
				{
					// Remove by name because persisted state can lack the existing container's fingerprint. Recreation discards its writable
					// filesystem, so try to pull a fresh image before creating the replacement. A failed pull is logged and creation is still
					// attempted.
					auto RemoveResult = co_await fp_RemoveEnvironmentContainerByName(_pEnvironment).f_Wrap();
					if (!RemoveResult)
					{
						_pEnvironment->f_SetStatus("Failed to remove the previous container: {}"_f << RemoveResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);
						co_return RemoveResult.f_GetException();
					}

					co_await fp_PullEnvironmentContainerImage(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to pull environment container image");

					_pEnvironment->m_ContainerLaunchID = fg_RandomID();
					_pEnvironment->m_ContainerRequestTicketMagic = fg_RandomID();
					_pEnvironment->m_ContainerFingerprint = Fingerprint;

					LaunchParameters = fg_Move(RunArguments);
				}

				// Track only mounts supplied by this launch configuration. Extra runtime arguments can add mounts that are not tracked here.
				_pEnvironment->m_ContainerMounts.f_Clear();
				for (auto *pMounts : {&ContainerLaunch.m_Mounts, &ContainerLaunch.m_ReadOnlyMounts})
				{
					for (auto &Mount : *pMounts)
						_pEnvironment->m_ContainerMounts.f_Insert(fg_TempCopy(pMounts->fs_GetKey(Mount)));
				}

				// Persist the launch ID and ticket magic before creation because the container's process environment retains them.
				{
					auto Result = co_await fp_UpdateEnvironmentJson(_pEnvironment).f_Wrap();
					if (!Result)
					{
						CStr Error = "Failed to save environment container state: {}"_f << Result.f_GetExceptionStr();
						_pEnvironment->f_SetStatus(Error, CAppManagerInterface::EStatusSeverity_Error);
						co_return DMibErrorInstance(Error);
					}
				}

				// An encryption close detects an overlapping start only after its mounts are recorded. Recheck storage after recording the
				// mounts and launch without suspending again. The check reads the extra mounts of the settings: an administrator doesn't remove
				// an extra mount and close its storage while the environment starts.
				{
					CStr Error;
					CAppManagerInterface::EStatusSeverity Severity;
					if (!fp_EnvironmentStorageReady(*_pEnvironment, Error, Severity) || !fp_EnvironmentMountsReady(*_pEnvironment, Error, Severity))
					{
						_pEnvironment->f_SetStatus(Error, Severity);
						co_return DMibErrorInstance("Cannot start environment '{}': {}"_f << _pEnvironment->m_Name << Error);
					}
				}

				_pEnvironment->m_LaunchID = _pEnvironment->m_ContainerLaunchID;
			}
		}

		TCPromiseFuturePair<void> LaunchedPromise;

		bool bOwnAppleContainerSystem = bContainer && LaunchExecutable == "container" && fp_UseOwnAppleContainerSystem();

		CProcessLaunchActor::CLaunch Launch = CProcessLaunchParams::fs_LaunchExecutable
			(
				LaunchExecutable
				, LaunchParameters
				, AgentWorkingDirectory
				, [this, _pEnvironment, LaunchedPromise = LaunchedPromise.m_Promise](CProcessLaunchStateChangeVariant const &_State, fp64 _TimeSinceStart)
				{
					if (_pEnvironment->m_bDeleted)
						return;

					switch (_State.f_GetTypeID())
					{
					case NProcess::EProcessLaunchState_Launched: break;
					case NProcess::EProcessLaunchState_LaunchFailed:
						{
							auto &LaunchError = _State.f_Get<NProcess::EProcessLaunchState_LaunchFailed>();
							_pEnvironment->f_SetStatus(fg_Format("Failed to launch agent: {}", LaunchError), CAppManagerInterface::EStatusSeverity_Error);

							if (!LaunchedPromise.f_IsSet())
								LaunchedPromise.f_SetException(DMibErrorInstance(LaunchError));

							_pEnvironment->m_bAgentLaunchFinished = true;

							auto Waiters = fg_Move(_pEnvironment->m_OnAgentLaunchFinished);
							for (auto &Promise : Waiters)
								Promise.f_SetResult();

							fp_OnEnvironmentAgentDisconnected(_pEnvironment);
						}
						break;
					case NProcess::EProcessLaunchState_Exited:
						{
							auto ExitStatus = _State.f_Get<NProcess::EProcessLaunchState_Exited>();

							if (!_pEnvironment->m_bStopping)
								_pEnvironment->f_SetStatus(fg_Format("Agent exited with {}", ExitStatus), CAppManagerInterface::EStatusSeverity_Error);

							if (!LaunchedPromise.f_IsSet())
								LaunchedPromise.f_SetException(DMibErrorInstance(fg_Format("Environment agent exited with '{}' before connecting", ExitStatus)));

							_pEnvironment->m_bAgentLaunchFinished = true;

							auto Waiters = fg_Move(_pEnvironment->m_OnAgentLaunchFinished);
							for (auto &Promise : Waiters)
								Promise.f_SetResult();

							fp_OnEnvironmentAgentDisconnected(_pEnvironment);
						}
						break;
					}
				}
			)
		;

		Launch.m_ToLog = CProcessLaunchActor::ELogFlag_All;
		if (mp_bLogLaunchesToStdErr)
			Launch.m_ToLog |= CProcessLaunchActor::ELogFlag_AdditionallyOutputToStdErr;
		Launch.m_LogName = fg_Format("Environment/{}/Agent", _pEnvironment->m_Name);

		auto &LaunchParams = Launch.m_Params;
		LaunchParams.m_bAllowExecutableLocate = bContainer;

		// The runtime client needs its inherited environment for settings such as the Docker context in HOME. Pass agent variables separately
		// with --env.
		if (!bContainer)
		{
			LaunchParams.m_Environment["HOME"] = AgentWorkingDirectory + "/.home";
			LaunchParams.m_Environment["TMPDIR"] = AgentWorkingDirectory + "/.tmp";
		}
		if (bOwnAppleContainerSystem)
			fp_ApplyAppleContainerLaunchEnvironment(LaunchParams);
		else if (bContainer && fp_UseOwnColimaSystem(_pEnvironment))
			fp_ApplyColimaLaunchEnvironment(LaunchParams);
		LaunchParams.m_bMergeEnvironment = true;
		LaunchParams.m_bCreateNewProcessGroup = true;
		LaunchParams.m_bShowLaunched = false;

		_pEnvironment->m_bAgentLaunchFinished = false;
		_pEnvironment->m_AgentLaunch = fg_ConstructActor<CDistributedAppInterfaceLaunchActor>
			(
				AgentAddress
				, mp_State.m_TrustManager
				, g_ActorFunctor / [_pEnvironment](CStr _HostID, CCallingHostInfo _HostInfo, CByteVector _Certificate) -> TCFuture<void>
				{
					if (_pEnvironment->m_bDeleted)
						co_return DMibErrorInstance("Environment deleted");

					_pEnvironment->m_AgentHostID = _HostID;

					co_return {};
				}
				, g_ActorFunctor / [_pEnvironment](NStr::CStr _Error) -> TCFuture<void>
				{
					if (_pEnvironment->m_bDeleted || _pEnvironment->f_IsStarted())
						co_return {};

					_pEnvironment->f_SetStatus(fg_Format("Agent failed to start: {}", _Error), CAppManagerInterface::EStatusSeverity_Error);

					co_return {};
				}
				, fg_Format("Environment/{}", _pEnvironment->m_Name)
				, _pEnvironment->m_LaunchID
				, false
				, bContainer ? _pEnvironment->m_ContainerRequestTicketMagic : CStr()
			)
		;

		auto LaunchSubscription = co_await _pEnvironment->m_AgentLaunch(&CProcessLaunchActor::f_Launch, Launch, fg_ThisActor(this)).f_Wrap();

		if (!LaunchSubscription)
		{
			_pEnvironment->f_SetStatus(fg_Format("Failed to launch agent: {}", LaunchSubscription.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);

			if (_pEnvironment->m_AgentLaunch)
				co_await fg_Move(_pEnvironment->m_AgentLaunch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent launch");

			co_return LaunchSubscription.f_GetException();
		}

		_pEnvironment->m_AgentLaunchSubscription = fg_Move(*LaunchSubscription);

		// The operation that requested the abort waits for startup to end and then stops any launched agent.
		if (auto pException = fCheckAbort())
			co_return pException;

		// Keep a registration that arrived while launch was being set up.
		if (!_pEnvironment->f_IsStarted())
		{
			// Registration completes startup. A launch failure or early exit fails the wait immediately.
			auto ConnectedFuture = _pEnvironment->m_OnAgentConnected.f_Insert().f_Future();

			fg_Move(LaunchedPromise.m_Future) > [_pEnvironment](TCAsyncResult<void> &&_Result)
				{
					if (_Result)
						return;

					auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
					for (auto &Promise : OnAgentConnected)
						Promise.f_SetException(_Result.f_GetException());
				}
			;

			auto ConnectedResult = co_await fg_Move(ConnectedFuture).f_Timeout(120.0, "Timed out waiting for the environment agent to connect").f_Wrap();

			if (!ConnectedResult)
			{
				_pEnvironment->f_SetStatus(fg_Format("Agent failed to connect: {}", ConnectedResult.f_GetExceptionStr()), CAppManagerInterface::EStatusSeverity_Error);
				fp_StopEnvironmentAfterFailedStart(_pEnvironment, "its agent failed to connect");
				co_return ConnectedResult.f_GetException();
			}
		}
		else
			fg_Move(LaunchedPromise.m_Future) > fg_LogError("Malterlib/Cloud/AppManager", "The launch of the agent of environment '{}' failed"_f << _pEnvironment->m_Name);

		if (auto pException = fp_CheckEnvironmentStartStillConnected(_pEnvironment))
			co_return pException;

		co_return {};
	}

	// Sets o_Error and returns an empty name if reading the computer name fails.
	CStr CAppManagerActor::fp_GetEnvironmentHostName(CEnvironment const &_Environment, CStr &o_Error)
	{
		// A Local agent uses the host's own name because it runs directly on the host.
		if (_Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
			return {};

		auto &Settings = _Environment.m_Settings;
		if (Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && fg_AppManager_ContainerSharesHostName(Settings.m_ContainerExtraArguments, Settings.m_ContainerNetwork))
			return {};

		// The Apple runtime names the host after the container and lacks a host name option. Its default capabilities also prevent the agent
		// from renaming it.
		if (Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && fsp_GetContainerRuntimeExecutable(Settings) == "container")
			return {};

		// The generated host name is excluded from the container fingerprint. Containers use it at creation, and a VM agent reads it from its
		// connection settings at daemon startup.
		try
		{
			return fg_AppManager_EnvironmentHostName(NProcess::NPlatform::fg_Process_GetComputerName(), _Environment.m_Name);
		}
		catch (CException const &_Exception)
		{
			o_Error = "Failed to get the computer name for the host name of environment '{}': {}"_f << _Environment.m_Name << _Exception;
			return {};
		}
	}

	void CAppManagerActor::fp_SendEnvironmentAgentConfig(CEnvironment &_Environment)
	{
		if (!_Environment.m_AgentInterface)
			return;

		CAppManagerEnvironmentInterface::CAgentConfig AgentConfig;

		AgentConfig.m_AutoUpdateConfig = fg_AppManager_EnvironmentAgentAutoUpdateConfig
			(
				_Environment.m_Settings.m_Type
				, _Environment.m_Settings.m_bContainerReadOnly
				, mp_State.m_ConfigDatabase.m_Data
			)
		;

		// The agent installs the OS dependencies of its own application inside
		// the environment. Reading installed version info makes them available even if
		// metadata settings were disabled when the distribution was added. These packages provide the patching tools, so omit the agent's
		// dependencies for read-only containers, which cannot install patches. After the agent application changes, the running agent installs
		// the dependencies of its replacement, which it needs at the restart. A Local agent installs them on the host without the host access
		// permission, as a host application installs its own: they come from the trusted package of an installed application, which configuring the
		// environment needs access to.
		auto pAgentApplication = fp_FindEnvironmentAgentApplication(_Environment);
		if (pAgentApplication && !(_Environment.m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && _Environment.m_Settings.m_bContainerReadOnly))
		{
			try
			{
				CApplicationSettings VersionInfoSettings;
				EApplicationSetting ChangedSettings = EApplicationSetting_None;
				VersionInfoSettings.f_FromVersionInfo(pAgentApplication->m_LastInstalledVersionInfo, ChangedSettings);
				AgentConfig.m_AgentOSDependencies = fg_Move(VersionInfoSettings.m_OSDependencies);
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Failed to read the OS dependencies of agent application '{}' from its version info: {}"
						, pAgentApplication->m_Name
						, _Exception
					)
				;
			}
		}

		// The environment's dependency list applies to its single OS, so use the all-OS selector.
		if (!_Environment.m_Settings.m_OSDependencies.f_IsEmpty())
			AgentConfig.m_OSDependencies["*"].f_Insert(_Environment.m_Settings.m_OSDependencies);

		auto *pFindEnvironment = mp_Environments.f_FindEqual(_Environment.m_Name);
		if (!pFindEnvironment)
			return;

		TCSharedPointer<CEnvironment> pEnvironment = *pFindEnvironment;

		// Configuration can take time to install packages, but unanswered guest calls must not indefinitely block launches or stops.
		pEnvironment->m_LastAgentConfigurationStart = CAppManagerGuestDeferral::fs_Now();
		if (!pEnvironment->m_nPendingAgentConfigurations)
			pEnvironment->m_AgentConfigurationDeferral.f_Update(true, pEnvironment->m_LastAgentConfigurationStart);
		++pEnvironment->m_nPendingAgentConfigurations;
		umint Sequence = ++pEnvironment->m_AgentConfigurationSequence;
		pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ConfigureAgent)
			(fg_Move(AgentConfig))
			.f_Timeout(60.0 * 60.0, "Timed out configuring the environment agent (1 hour)")
			> [pEnvironment, Sequence](TCAsyncResult<void> &&_Result)
			{
				// The guest controls the error text that can reach the host.
				CStr Error = _Result ? CStr() : fg_AppManager_SanitizeGuestText(_Result.f_GetExceptionStr(), 16 * 1024);
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to configure the agent of environment '{}': {}", pEnvironment->m_Name, Error);

				// Only the newest configuration can set m_AgentConfigurationError, regardless of completion order.
				if (Sequence == pEnvironment->m_AgentConfigurationSequence)
					pEnvironment->m_AgentConfigurationError = fg_Move(Error);

				if (--pEnvironment->m_nPendingAgentConfigurations)
					return;

				pEnvironment->m_AgentConfigurationDeferral.f_Update(false, CAppManagerGuestDeferral::fs_Now());

				auto OnConfigured = fg_Move(pEnvironment->m_OnAgentConfigured);
				for (auto &Promise : OnConfigured)
				{
					if (pEnvironment->m_AgentConfigurationError.f_IsEmpty())
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance(pEnvironment->m_AgentConfigurationError));
				}
			}
		;
	}

	// Waits for any pending configuration, retrying a failed configuration first when no request is pending. A failed configuration fails its
	// waiters also when a settings change queues another one before they resume, within one actor queue turn.
	TCFuture<void> CAppManagerActor::fp_WaitForEnvironmentAgentConfiguration(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (!_pEnvironment->m_AgentConfigurationError.f_IsEmpty() && !_pEnvironment->m_nPendingAgentConfigurations)
			fp_SendEnvironmentAgentConfig(*_pEnvironment);

		co_await fp_WaitForPendingAgentConfigurations(_pEnvironment);

		// A newer configuration can start and fail before this coroutine resumes through the actor queue.
		if (!_pEnvironment->m_AgentConfigurationError.f_IsEmpty() && !_pEnvironment->m_nPendingAgentConfigurations)
			co_return DMibErrorInstance(_pEnvironment->m_AgentConfigurationError);

		co_return {};
	}

	// For container and VM guests, wait for replies at most until the later of the current deferral deadline and the deferral limit after the
	// newest request was sent, and at most until _GuestDeferralsEnd, a deadline from CAppManagerGuestDeferral::fs_Now that a caller shares
	// with its other guest waits.
	TCFuture<void> CAppManagerActor::fp_WaitForPendingAgentConfigurations(TCSharedPointer<CEnvironment> _pEnvironment, TCOptional<fp64> _GuestDeferralsEnd)
	{
		if (!_pEnvironment->m_nPendingAgentConfigurations)
			co_return {};

		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
		{
			co_await _pEnvironment->m_OnAgentConfigured.f_Insert().f_Future();
			co_return {};
		}

		// Closely spaced configurations continue the same deferral.
		CStr TimeoutError = "The agent of environment '{}' did not finish its configuration within the limit of guest deferrals"_f << _pEnvironment->m_Name;
		fp64 End = fg_Max(_pEnvironment->m_AgentConfigurationDeferral.f_End(), _pEnvironment->m_LastAgentConfigurationStart + CAppManagerGuestDeferral::mc_LimitSeconds);
		if (_GuestDeferralsEnd)
			End = fg_Min(End, *_GuestDeferralsEnd);
		fp64 Remaining = End - CAppManagerGuestDeferral::fs_Now();

		// f_Timeout has millisecond resolution.
		if (Remaining < 0.001)
			co_return DMibErrorInstance(TimeoutError);

		co_await _pEnvironment->m_OnAgentConfigured.f_Insert().f_Future().f_Timeout(Remaining, TimeoutError);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_OnEnvironmentAgentConnected(TCSharedPointer<CEnvironment> _pEnvironment, TCDistributedActorInterface<CAppManagerEnvironmentInterface> _Interface)
	{
		if (_pEnvironment->m_bDeleted || _pEnvironment->m_bStopping || _pEnvironment->m_bForceStopped)
			co_return {};

		_pEnvironment->m_AgentInterface = fg_Move(_Interface);

		fp_SendEnvironmentAgentConfig(*_pEnvironment);

		_pEnvironment->m_bStarted = true;
		_pEnvironment->f_SetStatus("Running", CAppManagerInterface::EStatusSeverity_None);

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetResult();

		// The agent of a window session connects without a dependency pass, so automatic updates that the stop of the environment for the window
		// rescheduled run now.
		if (mp_bPendingAutoUpdate && !mp_bStoppingApp)
			fp_AutoUpdate_Update();

		co_return {};
	}

	void CAppManagerActor::fp_OnEnvironmentAgentDisconnected(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		bool bWasStarted = _pEnvironment->m_bStarted;

		_pEnvironment->m_bStarted = false;
		if (_pEnvironment->m_AgentInterface)
		{
			_pEnvironment->m_AgentInterface.f_Destroy().f_DiscardResult();
			_pEnvironment->m_AgentInterface.f_Clear();
		}
		if (_pEnvironment->m_AgentAppInterface)
		{
			_pEnvironment->m_AgentAppInterface.f_Destroy().f_DiscardResult();
			_pEnvironment->m_AgentAppInterface.f_Clear();
		}
		_pEnvironment->m_AgentHostID = {};

		// End reboot prevention when an agent disappears because no one else can report that its update ended. A reconnecting agent reports its
		// update again.
		_pEnvironment->f_SetAgentUpdateInProgress({});

		if (!_pEnvironment->m_bStopping && bWasStarted)
			_pEnvironment->f_SetStatus("Agent disconnected", CAppManagerInterface::EStatusSeverity_Error);

		// The Colima VM can exit along with the agent, so the next start must check it again.
		if (!_pEnvironment->m_bStopping && fp_UseOwnColimaSystem(_pEnvironment))
			mp_bColimaSystemReady = false;

		TCVector<TCSharedPointer<CApplication>> RelaunchApplications;
		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
				continue;

			pApplication->f_Clear();

			// Cancel pending registration and startup waits so the launch does not wait for its timeout.
			fp_AbortPendingDistributedAppWaits(*pApplication, "Environment '{}' agent disconnected"_f << _pEnvironment->m_Name);

			if (!_pEnvironment->m_bStopping && !pApplication->m_bStopped && !pApplication->m_bDeleted)
			{
				fp_ScheduleRelaunchApp(pApplication);
				RelaunchApplications.f_Insert(pApplication);
			}
		}

		// The container or virtual machine can outlive the agent connection, and the applications and mounts in it would
		// keep running unsupervised. That also holds for an OS update in progress, which this stop interrupts. A start runs
		// after this stop. An agent that disconnects again right after each start would otherwise restart the environment at once, so automatic
		// starts wait for a delay, as after a failed start.
		if (!_pEnvironment->m_bStopping && !_pEnvironment->m_bStarting && !_pEnvironment->m_bDeleted)
		{
			++_pEnvironment->m_nAutoStartDelays;
			fp_StopEnvironmentInternal(_pEnvironment) > [this, _pEnvironment](TCAsyncResult<void> &&_Result)
				{
					if (!_Result)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Error
								, "Failed to stop environment '{}' after its agent disconnected: {}"
								, _pEnvironment->m_Name
								, _Result.f_GetExceptionStr()
							)
						;
					}

					// The delayed launch of an application that ran in the environment, and a start that came during the stop, wait for the
					// stop without retrying, so the dependencies are checked again once it finished. That check starts an environment set to
					// start automatically, also one without applications whose guest shut itself down: it runs until it is stopped with
					// --environment-stop.
					if (!mp_bStoppingApp)
						fp_UpdateApplicationDependencies();

					fg_OneshotTimer
						(
							10.0
							, [this, _pEnvironment]() -> TCFuture<void>
							{
								--_pEnvironment->m_nAutoStartDelays;
								if (!mp_bStoppingApp)
									fp_UpdateApplicationDependencies();

								co_return {};
							}
						)
					;
				}
			;
		}

		// Start teardown before publishing state because dependency handling can immediately try to launch applications.
		for (auto &pApplication : RelaunchApplications)
		{
			fp_AppLaunchStateChanged
				(
					pApplication
					, "Environment '{}' stopped unexpectedly. Waiting to retry launching."_f << _pEnvironment->m_Name
					, CAppManagerInterface::EStatusSeverity_Error
				)
			;
		}
	}

	// Starts teardown without waiting and reports _Failure in the log. Recheck dependencies afterwards because a relaunch timer can expire
	// during teardown without scheduling another retry. The failure can repeat at once, so automatic starts of the environment wait for a delay,
	// as relaunches of applications do. The delay holds automatic starts from before the teardown, whose start can end before it stops.
	void CAppManagerActor::fp_StopEnvironmentAfterFailedStart(TCSharedPointer<CEnvironment> const &_pEnvironment, CStr const &_Failure)
	{
		++_pEnvironment->m_nAutoStartDelays;
		fp_StopEnvironmentInternal(_pEnvironment) > [this, _pEnvironment, _Failure](TCAsyncResult<void> &&_Result)
			{
				if (!_Result)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to stop environment '{}' after {}: {}", _pEnvironment->m_Name, _Failure, _Result.f_GetExceptionStr());

				fg_OneshotTimer
					(
						10.0
						, [this, _pEnvironment]() -> TCFuture<void>
						{
							--_pEnvironment->m_nAutoStartDelays;
							if (!mp_bStoppingApp)
								fp_UpdateApplicationDependencies();

							co_return {};
						}
					)
				;

				if (!mp_bStoppingApp)
					fp_UpdateApplicationDependencies();
			}
		;
	}

	// Stops without waiting for application idle state. Let the agent finish OS updates so interruption does not leave broken packages, in
	// container and VM environments until _GuestDeferralsEnd, which callers share across their stops. Shutdown doesn't wait for guest work: the
	// stop ends it.
	TCFuture<void> CAppManagerActor::fp_StopEnvironmentAfterAgentUpdates(TCSharedPointer<CEnvironment> _pEnvironment, fp64 _GuestDeferralsEnd)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		// New agent updates and file applies are refused, also those of operations in progress, so that only work already underway holds the
		// stop.
		++_pEnvironment->m_nGuestWorkClosed;
		auto ReopenGuestWork = g_OnScopeExit / [_pEnvironment]
			{
				--_pEnvironment->m_nGuestWorkClosed;
			}
		;

		// A stop during a file apply would leave the application partially installed. File applies end within their own timeouts.
		while ((_pEnvironment->f_AgentUpdateDefersStop(_GuestDeferralsEnd) || _pEnvironment->m_nFileApplies) && !_pEnvironment->m_bDeleted && !mp_bStoppingApp)
			co_await fg_Timeout(1.0);

		co_await fp_StopEnvironmentInternal(_pEnvironment);

		co_return {};
	}

	// Callers that need idle applications or completed agent updates must wait for them before the stop and close update admission. Fails if the
	// final container stop or the shutdown request for a VM owned by an --environment-window client fails. An accepted shutdown request does not
	// confirm power-off. Other teardown failures are logged.
	TCFuture<void> CAppManagerActor::fp_StopEnvironmentInternal(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// Wait for startup to abort before stopping, or it could launch the environment after teardown. Ask it to give up rather than waiting
		// through its guest connection timeout.
		if (_pEnvironment->m_bStarting && !_pEnvironment->m_bStopping && !_pEnvironment->m_bStartAbortRequested)
		{
			_pEnvironment->m_bStartAbortRequested = true;

			auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
			for (auto &Promise : OnAgentConnected)
				Promise.f_SetException(DMibErrorInstance("Environment '{}' is stopping"_f << _pEnvironment->m_Name));
		}

		// New starts wait for this stop from the end of the start it waits for, which resumes this coroutine through the actor queue.
		{
			++_pEnvironment->m_nStopsWaitingForStart;
			auto EndStartWait = g_OnScopeExit / [_pEnvironment]
				{
					--_pEnvironment->m_nStopsWaitingForStart;
				}
			;

			while (_pEnvironment->m_bStarting && !_pEnvironment->m_bStopping)
			{
				auto StartResult = co_await _pEnvironment->m_OnAgentConnected.f_Insert().f_Future().f_Wrap();
				if (!StartResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment '{}' start before stop failed: {}", _pEnvironment->m_Name, StartResult.f_GetExceptionStr());
			}
		}

		if (_pEnvironment->m_bStopping)
		{
			co_await _pEnvironment->m_OnStopFinished.f_Insert().f_Future();
			co_return {};
		}

		_pEnvironment->m_bStopping = true;

		// Another stop, as of an --environment-restart, supersedes the guest-requested restarts that wait, so it reopens the guest work that their
		// deadlines refuse at once, instead of when those restarts see the stop after their checks. The guest work of the started environment that
		// replaces it then isn't refused by the deadline of a restart that no longer runs.
		for (auto *pClosure : _pEnvironment->m_FileApplyClosures)
		{
			if (pClosure->m_bEndsWithStop)
				pClosure->f_End();
		}

		// Concurrent stops wait for this stop and share its result.
		CStr StopError;
		auto Cleanup = g_OnScopeExit / [_pEnvironment, &StopError]
			{
				_pEnvironment->m_bStopping = false;

				auto OnStopFinished = fg_Move(_pEnvironment->m_OnStopFinished);
				for (auto &Promise : OnStopFinished)
				{
					if (StopError.f_IsEmpty())
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance(StopError));
				}
			}
		;

		// Keep the agent available until all agent-mediated application stops finish, including stops already in progress. Each guest call of
		// those stops has its own timeout, also in a stop that began before the guest deadline of the caller's idle wait ended.
		{
			TCFutureVector<uint32> ApplicationStops;
			TCFutureVector<void> StartedStops;
			for (auto &pApplication : mp_Applications)
			{
				if (pApplication->m_pLaunchedEnvironment == _pEnvironment)
					pApplication->f_Stop(EStopFlag_AutoStart) > ApplicationStops;
				else if (pApplication->m_pStoppingEnvironment == _pEnvironment)
					pApplication->m_OnEnvironmentStopFinished.f_Insert().f_Future() > StartedStops;
			}

			auto [StopResults, StartedStopResults] = co_await (fg_AllDoneWrapped(ApplicationStops) + fg_AllDoneWrapped(StartedStops));
			for (auto &StopResult : StopResults)
			{
				if (!StopResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to stop application in environment '{}': {}", _pEnvironment->m_Name, StopResult.f_GetExceptionStr());
			}
		}

		_pEnvironment->m_bStarted = false;
		++_pEnvironment->m_nStops;

		// A logged-in guest can turn a host stop into a confirmation dialog. Request shutdown through a connected guest agent even for a
		// window-hosted VM. If this AppManager hosts the VM, wait up to 120 seconds for guest shutdown after an accepted request before calling
		// the host-side stop. Skip that wait if the request was unavailable or failed.
		bool bGuestShutdown = false;
		bool bWindowGuestShutdownFailed = false;
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_VM && _pEnvironment->m_AgentInterface)
		{
			// A VM owned by the --environment-window client has no machine actor here, so the guest agent must handle shutdown.
			bool bWindowHostedVM = _pEnvironment->m_bWindowOpen && !_pEnvironment->m_VMActor;

			auto ShutdownResult = co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_ShutdownEnvironment)()
				.f_Timeout(30.0, "Timed out requesting the environment shutdown")
				.f_Wrap()
			;

			if (ShutdownResult)
				bGuestShutdown = true;
			else
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to shut down environment '{}' from inside: {}", _pEnvironment->m_Name, ShutdownResult.f_GetExceptionStr());
				bWindowGuestShutdownFailed = bWindowHostedVM;
			}
		}

		{
			TCFutureVector<void> InterfaceDestroys;

			if (_pEnvironment->m_AgentInterface)
			{
				_pEnvironment->m_AgentInterface.f_Destroy() > InterfaceDestroys;
				_pEnvironment->m_AgentInterface.f_Clear();
			}

			if (_pEnvironment->m_AgentAppInterface)
			{
				_pEnvironment->m_AgentAppInterface.f_Destroy() > InterfaceDestroys;
				_pEnvironment->m_AgentAppInterface.f_Clear();
			}

			co_await fg_AllDone(InterfaceDestroys).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent interfaces");
		}

		_pEnvironment->m_AgentHostID = {};

		// A stopped agent cannot clear its update report.
		_pEnvironment->f_SetAgentUpdateInProgress({});

		// Stop through the runtime and wait for the attached client to exit on its own. Signal the client only if it remains. The Apple client
		// does not forward signals to the container.
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container && _pEnvironment->m_AgentLaunch)
		{
			co_await fp_StopEnvironmentContainer(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop environment container");

			if (!_pEnvironment->m_bAgentLaunchFinished)
			{
				auto WaitResult = co_await _pEnvironment->m_OnAgentLaunchFinished.f_Insert()
					.f_Future()
					.f_Timeout(30.0, "Timed out waiting for the environment agent client to exit")
					.f_Wrap()
				;

				if (!WaitResult)
				{
					DMibLogWithCategory
						(
							Malterlib/Cloud/AppManager
							, Warning
							, "The agent client for environment '{}' did not exit with the container: {}"
							, _pEnvironment->m_Name
							, WaitResult.f_GetExceptionStr()
						)
					;
				}
			}
		}

		if (_pEnvironment->m_AgentLaunch)
		{
			if (!_pEnvironment->m_bAgentLaunchFinished)
			{
				auto StopResult = co_await fg_TempCopy(_pEnvironment->m_AgentLaunch)(&CProcessLaunchActor::f_StopProcess).f_Wrap();
				if (!StopResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to stop agent for environment '{}': {}", _pEnvironment->m_Name, StopResult.f_GetExceptionStr());
			}

			co_await fg_Move(_pEnvironment->m_AgentLaunch).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment agent launch");
		}

		_pEnvironment->m_AgentLaunchSubscription.f_Clear();
		_pEnvironment->m_AgentTicketSubscription.f_Clear();

		// A machine without a local actor may belong to a window client or a window host that survived an abnormal AppManager exit. The next
		// start stops the stale host before opening the image.
		if (_pEnvironment->m_VMActor)
		{
			if (bGuestShutdown)
			{
				auto WaitResult = co_await fg_TempCopy(_pEnvironment->m_VMActor)(&NVirtualization::CVirtualMachineActor::f_WaitForStop, 120.0).f_Wrap();
				if (!WaitResult || !*WaitResult)
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "The guest for environment '{}' did not power off after the shutdown from inside", _pEnvironment->m_Name);
			}

			co_await fg_TempCopy(_pEnvironment->m_VMActor)(&NVirtualization::CVirtualMachineActor::f_Stop).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop environment virtual machine")
			;

			co_await fg_Move(_pEnvironment->m_VMActor).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy environment virtual machine");
		}

		// Keep the stopped container so its filesystem changes, including OS updates, survive reuse.
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container)
		{
			auto StopResult = co_await fp_StopEnvironmentContainer(_pEnvironment).f_Wrap();
			if (!StopResult)
			{
				StopError = StopResult.f_GetExceptionStr();
				_pEnvironment->f_SetStatus(StopError, CAppManagerInterface::EStatusSeverity_Error);
				co_return StopResult.f_GetException();
			}
		}

		if (bWindowGuestShutdownFailed)
		{
			StopError = "The virtual machine of environment '{}' runs in a window and did not shut down. Close the window to stop it."_f << _pEnvironment->m_Name;
			_pEnvironment->f_SetStatus(StopError, CAppManagerInterface::EStatusSeverity_Error);
			co_return DMibErrorInstance(StopError);
		}

		// The process of an application whose stop failed ended with the guest, as when its agent disconnects, so the launch that waits for a
		// stop that completes doesn't wait for one that nothing would run.
		for (auto &pApplication : mp_Applications)
		{
			if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
				continue;

			pApplication->f_Clear();
			pApplication->m_bStopIncomplete = false;
			fp_AbortPendingDistributedAppWaits(*pApplication, "Environment '{}' stopped"_f << _pEnvironment->m_Name);
		}

		// Teardown after a failure preserves the failure status.
		if (_pEnvironment->m_StatusSeverity != CAppManagerInterface::EStatusSeverity_Error)
			_pEnvironment->f_SetStatus("Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		co_return {};
	}

	// Fails pending agent connection, configuration and application startup waits, then disconnects their hosts. Attempts to kill the container,
	// force-stop a VM that AppManager owns through a machine actor, or terminate the process tree of a Local agent with its applications. A VM
	// owned by an --environment-window client keeps running. The agent interface cannot reattach. Only the shutdown and the destroy of the
	// AppManager force-stop environments.
	TCFuture<void> CAppManagerActor::fp_ForceStopGuestEnvironment(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_bForceStopped)
			co_return {};

		_pEnvironment->m_bForceStopped = true;

		_pEnvironment->m_bForceStopping = true;
		auto ForceStopFinished = g_OnScopeExit / [_pEnvironment]
			{
				_pEnvironment->m_bForceStopping = false;

				auto OnForceStopFinished = fg_Move(_pEnvironment->m_OnForceStopFinished);
				for (auto &Promise : OnForceStopFinished)
					Promise.f_SetResult();
			}
		;

		CStr Error = "Environment '{}' was force-stopped by the AppManager shutdown"_f << _pEnvironment->m_Name;

		if (_pEnvironment->m_bStarting)
			_pEnvironment->m_bStartAbortRequested = true;

		auto OnAgentConnected = fg_Move(_pEnvironment->m_OnAgentConnected);
		for (auto &Promise : OnAgentConnected)
			Promise.f_SetException(DMibErrorInstance(Error));

		auto OnAgentConfigured = fg_Move(_pEnvironment->m_OnAgentConfigured);
		for (auto &Promise : OnAgentConfigured)
			Promise.f_SetException(DMibErrorInstance(Error));

		TCSet<CStr> HostIDs;
		if (!_pEnvironment->m_AgentHostID.f_IsEmpty())
			HostIDs[_pEnvironment->m_AgentHostID];

		for (auto &pApplication : mp_Applications)
		{
			bool bInEnvironment
				= pApplication->m_Settings.m_LaunchEnvironment == _pEnvironment->m_Name
				|| pApplication->m_pLaunchedEnvironment == _pEnvironment
				|| pApplication->m_pStoppingEnvironment == _pEnvironment
			;

			if (!bInEnvironment)
				continue;

			fp_AbortPendingDistributedAppWaits(*pApplication, Error);

			if (!pApplication->m_AssociatedHostID.f_IsEmpty())
				HostIDs[pApplication->m_AssociatedHostID];
		}

		_pEnvironment->m_bStarted = false;

		// A kicked host can take seconds to close its connection when the guest doesn't answer, so the runtime stops the guest while the
		// connections close instead of after it, and the deadline of a shutdown leaves the stop its time.
		TCFutureVector<void> Disconnects;

		if (_pEnvironment->m_AgentInterface)
		{
			_pEnvironment->m_AgentInterface.f_Destroy() > Disconnects;
			_pEnvironment->m_AgentInterface.f_Clear();
		}

		if (_pEnvironment->m_AgentAppInterface)
		{
			_pEnvironment->m_AgentAppInterface.f_Destroy() > Disconnects;
			_pEnvironment->m_AgentAppInterface.f_Clear();
		}

		for (auto &HostID : HostIDs)
			mp_State.m_DistributionManager(&CActorDistributionManager::f_KickHost, HostID) > Disconnects;

		// The later unmount is unforced. If the container survives and still holds storage busy, closing encryption fails and leaves the mount
		// available for outstanding writes.
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Container)
			co_await fp_KillEnvironmentContainer(_pEnvironment).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill environment container");

		if (_pEnvironment->m_VMActor)
		{
			co_await fg_TempCopy(_pEnvironment->m_VMActor)(&NVirtualization::CVirtualMachineActor::f_ForceStop).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to force-stop environment virtual machine")
			;
		}

		// The graceful stop of a Local environment waits for its agent to exit, which ends the wait. Its applications run in the process tree of
		// the agent. A process that left that tree, like a worker that an application left running when it exited, isn't ended, as for the
		// process trees of host applications: applications end their own workers when they stop.
		if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local && _pEnvironment->m_AgentLaunch)
		{
			co_await fg_TempCopy(_pEnvironment->m_AgentLaunch)(&CProcessLaunchActor::f_TerminateProcessTree).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to terminate the agent of environment")
			;
		}

		co_await fg_AllDone(Disconnects).f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to disconnect the guest of an environment");

		co_return {};
	}

	void CAppManagerActor::fp_AbortPendingDistributedAppWaits(CApplication &_Application, CStr const &_Error)
	{
		auto OnRegister = fg_Move(_Application.m_OnRegisterDistributedApp);
		for (auto &Promise : OnRegister)
			Promise.f_SetException(DMibErrorInstance(_Error));

		auto OnStarted = fg_Move(_Application.m_OnStartedDistributedApp);
		for (auto &Promise : OnStarted)
			Promise.f_SetException(DMibErrorInstance(_Error));
	}

	void CAppManagerActor::fp_OnEnvironmentApplicationStateChange(TCSharedPointer<CEnvironment> const &_pEnvironment, CAppManagerEnvironmentInterface::CApplicationStateChange const &_Change)
	{
		auto *pFindApplication = mp_Applications.f_FindEqual(_Change.m_Application);
		if (!pFindApplication)
			return;

		auto pApplication = *pFindApplication;

		if (pApplication->m_pLaunchedEnvironment != _pEnvironment)
			return;

		// Suppress non-error reports while the distributed application has no registered interface or is still awaiting its startup result. The
		// agent reports every unrequested exit as an error, including status zero, before or after registration.
		if
		(
			_Change.m_StatusSeverity != CAppManagerInterface::EStatusSeverity_Error
			&& pApplication->m_Settings.m_bDistributedApp
			&& (!pApplication->m_bDistributedStartupFinished || !pApplication->m_AppInterface)
		)
		{
			return;
		}

		// A replacement process must report its own start result. A previous error fails pending interface waits.
		if (_Change.m_StatusSeverity == CAppManagerInterface::EStatusSeverity_Error)
		{
			pApplication->m_bDistributedStartupFinished = false;
			fp_AbortPendingDistributedAppWaits(*pApplication, _Change.m_Status);
		}

		fp_AppLaunchStateChanged(pApplication, _Change.m_Status, _Change.m_StatusSeverity);
	}

	TCFuture<void> CAppManagerActor::fp_ConfirmEnvironmentAppStart(TCSharedPointer<CApplication> _pApplication)
	{
		umint AppInterfaceAssignSequence = _pApplication->m_AppInterfaceAssignSequence;

		_pApplication->m_bDistributedStartupFinished = false;
		fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

		auto StartResult = co_await fp_WaitForApplicationStartResult(_pApplication).f_Wrap();

		// A deletion, another launch or a newer registration supersedes this result.
		if (_pApplication->m_bDeleted || _pApplication->m_bLaunching || _pApplication->m_AppInterfaceAssignSequence != AppInterfaceAssignSequence)
			co_return {};

		_pApplication->m_bDistributedStartupFinished = true;

		if (!StartResult)
		{
			fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << StartResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

			co_return {};
		}

		auto OnStarted = fg_Move(_pApplication->m_OnStartedDistributedApp);
		for (auto &Promise : OnStarted)
			Promise.f_SetResult();

		fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_AbortEnvironmentLaunch(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment)
	{
		// Stop an unconfirmed process before retrying, or the agent can reject the retry as already launched.
		if (_pEnvironment->m_AgentInterface && !_pApplication->m_bDeleted)
		{
			auto StopResult = co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
				(_pApplication->m_Name)
				.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
				.f_Wrap()
			;

			// If this stop fails, retain the environment association so a later stop can reach the surviving process through its agent.
			if (!StopResult)
			{
				DMibLogWithCategory
					(
						Malterlib/Cloud/AppManager
						, Error
						, "Failed to stop application '{}' after failed environment launch: {}"
						, _pApplication->m_Name
						, StopResult.f_GetExceptionStr()
					)
				;

				co_return {};
			}
		}

		if (_pApplication->m_pLaunchedEnvironment == _pEnvironment)
			_pApplication->f_ClearEnvironmentLaunch();

		_pApplication->m_bLaunched = false;

		if (!_pApplication->m_bStopped && !_pApplication->m_bDeleted)
			fp_ScheduleRelaunchApp(_pApplication);

		co_return {};
	}

	auto CAppManagerActor::fp_LaunchAppInEnvironment(TCSharedPointer<CApplication> _pApplication, TCSharedPointer<CEnvironment> _pEnvironment) -> TCFuture<CAppLaunchResult>
	{
		auto fStoppedManuallyError = [&]() -> CExceptionPointer
			{
				if (!_pEnvironment->m_bStoppedManually)
					return nullptr;

				CStr Status = "Environment '{}' was stopped. Start it with --environment-start."_f << _pEnvironment->m_Name;
				fp_AppLaunchStateChanged(_pApplication, Status, CAppManagerInterface::EStatusSeverity_Warning);

				return DMibErrorInstance(Status);
			}
		;

		if (auto pException = fStoppedManuallyError())
			co_return pException;

		// Treat the rest of the launch as a guest wait for containers and VMs, through application registration and startup. A Local launch
		// counts as host work.
		bool bGuestWait = _pEnvironment->m_Settings.m_Type != CAppManagerInterface::EEnvironmentType_Local;
		if (bGuestWait)
			++_pApplication->m_nGuestWaits;
		auto EndGuestWait = g_OnScopeExit / [_pApplication, bGuestWait]
			{
				if (bGuestWait)
					--_pApplication->m_nGuestWaits;
			}
		;

		TCVector<CStr> LowPortExecutables;
		TCAsyncResult<NWeb::NHTTP::CUrl> InterfaceAddress;

		// The application can be removed while the environment is prepared. Finish the launch outside the cancellation scope so any resulting
		// guest process can be stopped.
		{
			auto OnResume = co_await fg_OnResume
				(
					[_pApplication]() -> CExceptionPointer
					{
						if (_pApplication->m_bDeleted)
							return DMibErrorInstance("Application deleted");

						return {};
					}
				)
			;

			auto EnsureResult = co_await fp_EnsureEnvironmentStarted(_pEnvironment).f_Wrap();

			if (!EnsureResult)
			{
				if (auto pException = fStoppedManuallyError())
					co_return pException;

				fp_AppLaunchStateChanged
					(
						_pApplication
						, "Failed to start environment '{}': {}"_f << _pEnvironment->m_Name << EnsureResult.f_GetExceptionStr()
						, CAppManagerInterface::EStatusSeverity_Error
					)
				;

				if (!_pApplication->m_bStopped)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return EnsureResult.f_GetException();
			}

			// A Local agent runs with the host AppManager's privileges. Pass only executables whose digests match those recorded when
			// capabilities could not be set. A container or VM agent gets all low-port executables because changing owners at launch clears
			// their capabilities.
			if (_pEnvironment->m_Settings.m_Type == CAppManagerInterface::EEnvironmentType_Local)
			{
#ifdef DPlatformFamily_Linux
				if (!_pApplication->m_LowPortExecutablesToGrant.f_IsEmpty())
				{
					auto BlockingActorCheckout = fg_BlockingActor();

					auto InstalledResult = co_await
						(
							g_Dispatch(BlockingActorCheckout) / [Directory = _pApplication->f_GetDirectory(), ToGrant = _pApplication->m_LowPortExecutablesToGrant]()
							{
								TCVector<CStr> Installed;
								for (auto &Digest : ToGrant)
								{
									auto &Executable = ToGrant.fs_GetKey(Digest);
									try
									{
										if (!fg_AppManager_InstalledLowPortExecutablePath(Directory, Executable, Digest).f_IsEmpty())
											Installed.f_Insert(Executable);
									}
									catch (CException const &_Exception)
									{
										DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the low port executable '{}': {}", Directory / Executable, _Exception);
									}
								}

								return Installed;
							}
						)
						.f_Wrap()
					;

					if (InstalledResult)
						LowPortExecutables = fg_Move(*InstalledResult);
					else
						fg_Move(InstalledResult) > fg_LogError("Malterlib/Cloud/AppManager", "Failed to read the low port executables");
				}
#endif
			}
			else if (auto pLowPortExecutables = _pApplication->m_LastInstalledVersionInfo.m_ExtraInfo.f_GetMember("LowPortExecutables", EJsonType_Array))
			{
				for (auto &Executable : pLowPortExecutables->f_Array())
				{
					if (Executable.f_IsString())
						LowPortExecutables.f_Insert(Executable.f_String());
				}
			}

			InterfaceAddress = co_await fp_EnsureEnvironmentListen(_pEnvironment).f_Wrap();

			if (!InterfaceAddress)
			{
				fp_AppLaunchStateChanged
					(
						_pApplication
						, "Failed to ensure listen for environment '{}': {}"_f << _pEnvironment->m_Name << InterfaceAddress.f_GetExceptionStr()
						, CAppManagerInterface::EStatusSeverity_Error
					)
				;

				if (!_pApplication->m_bStopped)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return InterfaceAddress.f_GetException();
			}

			// Wait for agent configuration at the last suspension before launch. Repeat if a settings change, such as a new OS dependency,
			// queued another configuration while the wait was suspended.
			// The wait's result resumes this coroutine through the actor queue. A configuration that starts as the wait completes can't also
			// fail before that, since its reply needs a guest round trip.
			auto ConfigureResult = co_await fp_WaitForEnvironmentAgentConfiguration(_pEnvironment).f_Wrap();
			while (ConfigureResult && _pEnvironment->m_nPendingAgentConfigurations)
				ConfigureResult = co_await fp_WaitForEnvironmentAgentConfiguration(_pEnvironment).f_Wrap();

			if (!ConfigureResult)
			{
				fp_AppLaunchStateChanged
					(
						_pApplication
						, "Failed to configure environment '{}': {}"_f << _pEnvironment->m_Name << ConfigureResult.f_GetExceptionStr()
						, CAppManagerInterface::EStatusSeverity_Error
					)
				;

				if (!_pApplication->m_bStopped)
					fp_ScheduleRelaunchApp(_pApplication);

				co_return ConfigureResult.f_GetException();
			}
		}

		// A stop during startup could not stop an application that the agent had not yet launched.
		if (_pApplication->m_bStopped)
			co_return DMibErrorInstance("Application was stopped while its environment was prepared");

		// The waits for the environment can end after shutdown or a destroy began, whose stops don't cover an application launched after they started
		if (mp_State.m_bStoppingApp || mp_bLaunchesEndedAtShutdown)
			co_return DMibErrorInstance("The AppManager is shutting down");

		CStr NewLaunchID = fg_RandomID();
		_pApplication->m_LaunchID = NewLaunchID;
		umint AppInterfaceAssignSequence = _pApplication->m_AppInterfaceAssignSequence;

		CAppManagerEnvironmentInterface::CEnvironmentLaunch Launch;
		Launch.m_Name = _pApplication->m_Name;

		if (!fp_EnvironmentUsesRemoteStorage(*_pEnvironment))
			Launch.m_Directory = _pApplication->f_GetDirectory();
		Launch.m_Executable = _pApplication->m_Settings.m_Executable;
		Launch.m_Parameters = _pApplication->m_Settings.m_ExecutableParameters;
		Launch.m_RunAsUser = _pApplication->m_Settings.m_RunAsUser;
		Launch.m_RunAsGroup = _pApplication->m_Settings.m_RunAsGroup;
		Launch.m_bRunAsUserHasShell = _pApplication->m_Settings.m_bRunAsUserHasShell;
#ifdef DPlatformFamily_Windows
		Launch.m_RunAsUserPassword = _pApplication->m_Settings.m_RunAsUserPassword;
#endif
		Launch.m_bDistributedApp = _pApplication->m_Settings.m_bDistributedApp;
		Launch.m_InterfaceAddress = InterfaceAddress->f_Encode();
		Launch.m_LaunchID = _pApplication->m_LaunchID;
		// Staging creates accounts before application OS dependencies are installed. Supported Linux images already contain useradd and
		// groupadd.
		Launch.m_OSDependencies = _pApplication->m_Settings.m_OSDependencies;
		Launch.m_LowPortExecutables = fg_Move(LowPortExecutables);

		if (auto pException = fStoppedManuallyError())
			co_return pException;

		// Agent disconnects relaunch only associated applications, and environment stops stop only associated applications. Check the connection
		// and record the association without suspending.
		if (!_pEnvironment->f_IsStarted() || _pEnvironment->m_bStopping)
		{
			CStr Error = "Environment '{}' stopped before the launch"_f << _pEnvironment->m_Name;
			fp_AppLaunchStateChanged(_pApplication, Error, CAppManagerInterface::EStatusSeverity_Error);

			if (!_pApplication->m_bStopped)
				fp_ScheduleRelaunchApp(_pApplication);

			co_return DMibErrorInstance(Error);
		}

		// The application can request its ticket before the launch call returns, so set the association before the call.
		_pApplication->m_pLaunchedEnvironment = _pEnvironment;

		auto LaunchResult = co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_LaunchApplication)
			(fg_Move(Launch))
			.f_Timeout(60.0 * 60.0, "Timed out launching application in environment (1 hour)")
			.f_Wrap()
		;

		if (_pApplication->m_bDeleted)
		{
			// A removal can finish before the agent launches the application. Stop that process unless a replacement entry with the same name
			// uses the environment.
			auto *pCurrent = mp_Applications.f_FindEqual(_pApplication->m_Name);
			if (_pEnvironment->m_AgentInterface && (!pCurrent || (*pCurrent)->m_pLaunchedEnvironment != _pEnvironment))
			{
				co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
					(_pApplication->m_Name)
					.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
					.f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop application launched after its removal")
				;
			}

			co_return DMibErrorInstance("Application deleted");
		}

		if (!LaunchResult)
		{
			fp_AppLaunchStateChanged
				(
					_pApplication
					, "Failed launch in environment '{}': {}"_f << _pEnvironment->m_Name << fg_AppManager_SanitizeGuestText(LaunchResult.f_GetExceptionStr(), 16 * 1024)
					, CAppManagerInterface::EStatusSeverity_Error
				)
			;

			// A failed launch call can leave a running process. Stop it before trying again.
			co_await fp_AbortEnvironmentLaunch(_pApplication, _pEnvironment);

			co_return LaunchResult.f_GetException();
		}

		// A stop or disconnect clears the association and can occur before the agent creates the process. Stop the process when the launch
		// returns.
		if (_pApplication->m_pLaunchedEnvironment != _pEnvironment)
		{
			if (_pEnvironment->m_AgentInterface && !_pApplication->m_bDeleted)
			{
				co_await _pEnvironment->m_AgentInterface.f_CallActor(&CAppManagerEnvironmentInterface::f_StopApplication)
					(_pApplication->m_Name)
					.f_Timeout(60.0 * 60.0, "Timed out stopping application in environment (1 hour)")
					.f_Wrap()
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to stop application launched after its stop")
				;
			}

			co_return DMibErrorInstance("Application was stopped while launching in environment '{}'"_f << _pEnvironment->m_Name);
		}

		// Adopt a surviving process under the launch ID it already uses.
		_pApplication->m_LaunchID = fg_Move(*LaunchResult);

		// An adopted process keeps its registration. A fresh process can register before launch returns, so on a fresh launch discard only an
		// interface that was assigned before the launch.
		if (_pApplication->m_LaunchID == NewLaunchID && _pApplication->m_AppInterfaceAssignSequence == AppInterfaceAssignSequence)
			fp_DiscardPreviousAppInterface(*_pApplication);

		_pApplication->m_bLaunched = true;
		_pApplication->m_bStopIncomplete = false;

		if (!_pApplication->m_Settings.m_bDistributedApp)
		{
			fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

			co_return CAppLaunchResult{};
		}

		// The application connects its distributed app interface directly to this
		// AppManager through the environment listen
		if (!_pApplication->m_AppInterface)
		{
			fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for distributed app register)", CAppManagerInterface::EStatusSeverity_Warning);

			auto RegisterResult = co_await fp_WaitForApplicationRegistration(*_pApplication).f_Timeout(60.0 * 60.0, "Timed out waiting for application to register (1 hour)").f_Wrap();

			if (_pApplication->m_bDeleted)
				co_return {};

			if (!RegisterResult)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to register: {}", _pApplication->m_Name, RegisterResult.f_GetExceptionStr());

				fp_AppLaunchStateChanged(_pApplication, "Launched (app register failed: '{}')"_f << RegisterResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

				// Shutdown ends the wait and stops the application gracefully through its environment, which runs its pre-stop hook
				if (mp_bStoppingApp)
					co_return {RegisterResult.f_GetExceptionStr()};

				co_await fp_AbortEnvironmentLaunch(_pApplication, _pEnvironment);

				co_return {RegisterResult.f_GetExceptionStr()};
			}
		}

		if (!_pApplication->m_AppInterface)
			co_return DMibErrorInstance("Internal error: No app interface");

		fp_AppLaunchStateChanged(_pApplication, "Launched (waiting for app to fully start)", CAppManagerInterface::EStatusSeverity_Warning);

		auto StartResult = co_await fp_WaitForApplicationStartResult(_pApplication).f_Wrap();

		if (_pApplication->m_bDeleted)
			co_return {};

		if (_pApplication->m_bLaunching)
			_pApplication->m_bDistributedStartupFinished = true;

		if (!StartResult)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Launched app '{}' failed to start up: {}", _pApplication->m_Name, StartResult.f_GetExceptionStr());

			fp_AppLaunchStateChanged(_pApplication, "Launched (app startup failed: '{}')"_f << StartResult.f_GetExceptionStr(), CAppManagerInterface::EStatusSeverity_Error);

			// Shutdown ends the wait and stops the application gracefully through its environment, which runs its pre-stop hook
			if (mp_bStoppingApp)
				co_return {StartResult.f_GetExceptionStr()};

			co_await fp_AbortEnvironmentLaunch(_pApplication, _pEnvironment);

			co_return {StartResult.f_GetExceptionStr()};
		}

		for (auto &OnStartedDistributedApp : _pApplication->m_OnStartedDistributedApp)
			OnStartedDistributedApp.f_SetResult();

		_pApplication->m_OnStartedDistributedApp.f_Clear();

		fp_AppLaunchStateChanged(_pApplication, "Launched", CAppManagerInterface::EStatusSeverity_None);

		co_return CAppLaunchResult{};
	}
}
