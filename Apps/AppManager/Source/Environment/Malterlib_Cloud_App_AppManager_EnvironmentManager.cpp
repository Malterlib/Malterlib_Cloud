// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CEnvironmentManager::f_SetEnvironmentSensorStatus(TCSharedPointer<CEnvironment> _pEnvironment, CStr _Status, CAppManagerInterface::EStatusSeverity _Severity)
		-> TCFuture<void>
	{
		if (!mp_pThis->mp_bEnableApplicationStatusSensors)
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

				_pEnvironment->m_StatusSensorReporter = co_await mp_pThis->fp_OpenSensorReporter(fg_Move(SensorInfo));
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
					case CAppManagerInterface::EStatusSeverity_Warning:
						{
							// Retries of a failing start must not end the problem
							if (_pEnvironment->m_LastReporterSensorStatus && !_pEnvironment->m_bStoppedManually)
								return fg_Max(_pEnvironment->m_LastReporterSensorStatus->m_Severity, CDistributedAppSensorReporter::EStatusSeverity_Info);

							return CDistributedAppSensorReporter::EStatusSeverity_Info;
						}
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

	void CAppManagerActor::CEnvironmentManager::f_ReadEnvironmentsState()
	{
		if (auto pColima = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("ColimaSettings"))
		{
			if (auto pValue = pColima->f_GetMember("CPUCount", EJsonType_Integer))
				m_ColimaSizing.m_CPUCount = (uint32)pValue->f_Integer();
			if (auto pValue = pColima->f_GetMember("MemoryMB", EJsonType_Integer))
				m_ColimaSizing.m_MemoryMB = (uint64)pValue->f_Integer();
			if (auto pValue = pColima->f_GetMember("DiskGB", EJsonType_Integer))
				m_ColimaSizing.m_DiskGB = (uint64)pValue->f_Integer();
		}

		if (auto pVMSettings = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("VMSettings"))
		{
			if (auto pValue = pVMSettings->f_GetMember("Window", EJsonType_Boolean))
				m_bVMWindow = pValue->f_Boolean();
		}

		auto pEnvironments = mp_pThis->mp_State.m_StateDatabase.m_Data.f_GetMember("Environments");
		if (!pEnvironments)
			return;

		for (auto &EnvironmentEntry : pEnvironments->f_Object())
		{
			CStr const &Name = EnvironmentEntry.f_Name();
			auto &EnvironmentJson = EnvironmentEntry.f_Value();

			auto &Environment = *(m_Environments[Name] = fg_Construct(Name, mp_pThis));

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
			if (Environment.m_bStoppedManually)
			{
				Environment.m_Status = "Stopped";
				Environment.m_StatusSeverity = CAppManagerInterface::EStatusSeverity_Warning;
			}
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
				Environment.m_InstanceState.m_ContainerFingerprint = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerLaunchID", EJsonType_String))
				Environment.m_InstanceState.m_ContainerLaunchID = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerRequestTicketMagic", EJsonType_String))
				Environment.m_InstanceState.m_ContainerRequestTicketMagic = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("ContainerMounts", EJsonType_Array))
			{
				for (auto &Mount : pValue->f_Array())
					Environment.m_InstanceState.m_ContainerMounts.f_Insert(fg_TempCopy(Mount.f_String()));
			}
			if (auto pValue = EnvironmentJson.f_GetMember("ListenPort", EJsonType_Integer))
				Environment.m_ListenPort = (uint32)pValue->f_Integer();
			if (auto pValue = EnvironmentJson.f_GetMember("VMMACAddress", EJsonType_String))
				Environment.m_InstanceState.m_VMMACAddress = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMAgentLaunchID", EJsonType_String))
				Environment.m_InstanceState.m_VMAgentLaunchID = pValue->f_String();
			if (auto pValue = EnvironmentJson.f_GetMember("VMAgentFingerprint", EJsonType_String))
				Environment.m_InstanceState.m_VMAgentFingerprint = pValue->f_String();

			// Reuse the saved launch ID to recognize an agent from a surviving container.
			Environment.m_LaunchID = Environment.m_InstanceState.m_ContainerLaunchID;

			if (Environment.m_LaunchID.f_IsEmpty())
				Environment.m_LaunchID = Environment.m_InstanceState.m_VMAgentLaunchID;
		}
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_UpdateEnvironmentJson(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		if (_pEnvironment->m_bDeleted)
			co_return DMibErrorInstance("Environment has been deleted");

		if (_pEnvironment->m_bRemovedFromState)
			co_return DMibErrorInstance("Environment is being removed");

		fp_WriteEnvironmentJson(*_pEnvironment);

		co_return co_await mp_pThis->mp_State.m_StateDatabase.f_Save();
	}

	// After a failed save, call this with the restored state, since a later save would otherwise store the change that failed
	void CAppManagerActor::CEnvironmentManager::fp_WriteEnvironmentJson(CEnvironment const &_Environment)
	{
		auto &Environment = _Environment;
		auto &Settings = Environment.m_Settings;

		auto &EnvironmentJson = mp_pThis->mp_State.m_StateDatabase.m_Data["Environments"][Environment.m_Name];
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

		EnvironmentJson["ContainerFingerprint"] = Environment.m_InstanceState.m_ContainerFingerprint;
		EnvironmentJson["ContainerLaunchID"] = Environment.m_InstanceState.m_ContainerLaunchID;
		EnvironmentJson["ContainerRequestTicketMagic"] = Environment.m_InstanceState.m_ContainerRequestTicketMagic;
		{
			auto &MountsJson = EnvironmentJson["ContainerMounts"].f_Array();
			MountsJson.f_Clear();
			for (auto &Mount : Environment.m_InstanceState.m_ContainerMounts)
				MountsJson.f_Insert(Mount);
		}
		EnvironmentJson["ListenPort"] = Environment.m_ListenPort;
		EnvironmentJson["VMMACAddress"] = Environment.m_InstanceState.m_VMMACAddress;
		EnvironmentJson["VMAgentLaunchID"] = Environment.m_InstanceState.m_VMAgentLaunchID;
		EnvironmentJson["VMAgentFingerprint"] = Environment.m_InstanceState.m_VMAgentFingerprint;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_SetEnvironmentStoppedManually(TCSharedPointer<CEnvironment> _pEnvironment, bool _bStoppedManually)
	{
		// A failed removal saves the environment again, also with a flag that was changed meanwhile
		if (_pEnvironment->m_bRemovedFromState)
			co_return DMibErrorInstance("Environment is being removed");

		// Automatic updates for applications with guest-managed storage skip manually stopped environments. Clearing that state prompts
		// another automatic-update check.
		if (!_bStoppedManually && _pEnvironment->m_bStoppedManually)
			mp_pThis->mp_bPendingAutoUpdate = true;

		_pEnvironment->m_bStoppedManually = _bStoppedManually;

		// Save also when the flag did not change, since an earlier save can have failed or still be running
		co_return co_await fp_UpdateEnvironmentJson(_pEnvironment);
	}

	CAppManagerInterface::CEnvironmentInfo CAppManagerActor::CEnvironmentManager::f_GetEnvironmentInfo(CEnvironment const &_Environment)
	{
		auto &Settings = _Environment.m_Settings;

		CAppManagerInterface::CEnvironmentInfo OutEnvironment;

		OutEnvironment.m_Status = _Environment.m_Status;
		OutEnvironment.m_StatusSeverity = _Environment.m_StatusSeverity;
		OutEnvironment.m_HostID = _Environment.m_AgentHostID;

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

		for (auto &pApplication : mp_pThis->mp_Applications)
		{
			if (pApplication->m_Settings.m_LaunchEnvironment == _Environment.m_Name)
				OutEnvironment.m_Applications[pApplication->m_Name];
		}

		return OutEnvironment;
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_RegisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto Permissions = fg_CreateSet<CStr>(fg_Format("AppManager/Environment/{}", _pEnvironment->m_Name));
		co_return co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_RegisterPermissions, fg_Move(Permissions));
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::fp_UnregisterEnvironmentPermissions(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		auto Permissions = fg_CreateSet<CStr>(fg_Format("AppManager/Environment/{}", _pEnvironment->m_Name));
		co_return co_await mp_pThis->mp_State.m_TrustManager(&CDistributedActorTrustManager::f_UnregisterPermissions, fg_Move(Permissions));
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::CEnvironmentManager::fp_FindEnvironmentAgentApplication(CEnvironment const &_Environment)
	{
		return fp_FindAgentApplication(_Environment.m_Settings.m_AgentApplication);
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::CEnvironmentManager::fp_FindAgentApplication(CStr const &_AgentApplication)
	{
		// An exact SelfUpdate.<Platform> name can identify a matching distribution or a self-update source. The fallback below applies
		// only to the host platform's alias.
		auto *pFindApplication = mp_pThis->mp_Applications.f_FindEqual(_AgentApplication);
		if
		(
			pFindApplication
			&& (!_AgentApplication.f_StartsWith("SelfUpdate.") || (*pFindApplication)->m_Settings.m_bSelfUpdateSource || !(*pFindApplication)->f_AgentDistributionPlatform().f_IsEmpty())
		)
		{
			return *pFindApplication;
		}

		// A host-platform agent alias can resolve to the self-update source with permission to access the alias.
		if (_AgentApplication == CStr("SelfUpdate.{}"_f << DMalterlibCloudPlatform))
		{
			for (auto &pApplication : mp_pThis->mp_Applications)
			{
				if (pApplication->m_Settings.m_bSelfUpdateSource && !pApplication->m_bDeleted)
					return pApplication;
			}
		}

		return {};
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::CEnvironmentManager::f_GetEnvironmentParentApplication(CEnvironment const &_Environment)
	{
		if (_Environment.m_Settings.m_ParentApplication.f_IsEmpty())
			return {};

		auto *pFindApplication = mp_pThis->mp_Applications.f_FindEqual(_Environment.m_Settings.m_ParentApplication);
		if (!pFindApplication)
			return {};

		return *pFindApplication;
	}

	CStr CAppManagerActor::CEnvironmentManager::f_GetEnvironmentStorageDirectory(CEnvironment const &_Environment)
	{
		if (auto pParentApplication = f_GetEnvironmentParentApplication(_Environment))
			return fg_Format("{}/{}/{}", pParentApplication->f_GetDirectory(), mcp_pEnvironmentStorageDirectory, _Environment.m_Name);

		return fg_Format("{}/{}/{}", mp_pThis->mp_State.m_RootDirectory, mcp_pEnvironmentStorageDirectory, _Environment.m_Name);
	}

	// Keep the agent files host-written and expose them to the container through a read-only mount.
	CStr CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentAgentDirectory(CEnvironment const &_Environment)
	{
		return f_GetEnvironmentStorageDirectory(_Environment) / "Agent";
	}

	// Host-managed storage metadata stays outside the guest-written mount.
	CStr CAppManagerActor::CEnvironmentManager::fp_GetEnvironmentDataDirectory(CEnvironment const &_Environment)
	{
		return f_GetEnvironmentStorageDirectory(_Environment) / "Data";
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentAccess(CStr _Name, CCallingHostInfo _CallingHostInfo)
	{
		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", _Name)}.f_Description("Access environment {} in AppManager"_f << _Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_pThis->mp_Permissions.f_HasPermissions("Access environment in AppManager", Permissions, _CallingHostInfo) % "Permission denied accessing environment" % Auditor
			)
		;

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment access, environment name)", Permissions["Environment"]);

		co_return {};
	}

	// A settings change that restarts environments needs access to each affected environment.
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentRestartAccess(TCVector<CStr> _Names, CStr _Description, CCallingHostInfo _CallingHostInfo)
	{
		if (_Names.f_IsEmpty())
			co_return {};

		auto Auditor = mp_pThis->f_Auditor({}, _CallingHostInfo);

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
				mp_pThis->mp_Permissions.f_HasPermissions(_Description, Permissions, _CallingHostInfo) % "Permission denied accessing environment" % Auditor
			)
		;

		for (auto &Name : _Names)
		{
			if (!HasPermissions[Name])
				co_return Auditor.f_AccessDenied("(Restart environment to apply settings, environment name)", Permissions[Name]);
		}

		co_return {};
	}

	CStr CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentAcceptsApplications(CStr const &_Name)
	{
		auto *pFindEnvironment = m_Environments.f_FindEqual(_Name);
		if (!pFindEnvironment)
			return "Launch environment '{}' does not exist. Add it with --environment-add."_f << _Name;

		if ((*pFindEnvironment)->m_bRemoving)
			return "Launch environment '{}' is being removed"_f << _Name;

		// Refuse new applications and staging while a removal must finish deleting this environment's data.
		if ((*pFindEnvironment)->m_bDataRemovalStarted)
			return "A removal of launch environment '{}' deleted part of its data. Remove it again with --delete-application-data."_f << _Name;

		return {};
	}

	CAppManagerActor::CEnvironmentManager::CEnvironmentManager(CAppManagerActor *_pThis)
		: mp_pThis(_pThis)
	{
	}

	auto CAppManagerActor::CEnvironmentManager::f_EnvironmentFromHostID(CStr const &_HostID) -> TCSharedPointer<CEnvironment>
	{
		if (_HostID.f_IsEmpty())
			return nullptr;

		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_AgentHostID == _HostID)
				return pEnvironment;
		}

		return nullptr;
	}
}
