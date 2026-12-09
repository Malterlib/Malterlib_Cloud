// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	CAppManagerActor::CEnvironment::CEnvironment(CStr const &_Name, CAppManagerActor *_pThis)
		: m_Name(_Name)
		, m_pThis(_pThis)
	{
	}

	CAppManagerActor::CApplication::CApplication(CStr const &_Name, CAppManagerActor *_pThis)
		: m_Name(_Name)
		, m_pThis(_pThis)
	{
	}

	CStr const &CAppManagerActor::CVersionManagerApplication::f_GetApplicationName() const
	{
		return TCMap<CStr, CVersionManagerApplication>::fs_GetKey(*this);
	}

	TCDistributedActor<CVersionManager> const &CAppManagerActor::CVersionManagerState::f_GetManager() const
	{
		return TCMap<TCDistributedActor<CVersionManager>, CVersionManagerState>::fs_GetKey(*this);
	}

	TCDistributedActor<CCloudManager> const &CAppManagerActor::CCloudManagerState::f_GetManager() const
	{
		return TCMap<TCDistributedActor<CCloudManager>, CCloudManagerState>::fs_GetKey(*this);
	}

	CAppManagerActor::CRemoteApplicationKey::CRemoteApplicationKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo)
		: m_Group(_AppInfo.m_Group)
		, m_VersionManagerApplication(_AppInfo.m_VersionManagerApplication)
	{
	}

	CAppManagerActor::CRemoteApplicationKey::CRemoteApplicationKey(CApplicationSettings const &_Settings)
		: m_Group(_Settings.m_UpdateGroup)
		, m_VersionManagerApplication(_Settings.m_VersionManagerApplication)
	{
	}

	// An application without a version manager application, such as one installed only from local packages, isn't in an update group with
	// the applications of other hosts, so its hosts don't hold each other's coordinated updates. An earlier AppManager also saved the own host
	// under an empty group and version manager application by mistake.
	bool CAppManagerActor::CRemoteApplicationKey::f_TracksKnownHosts() const
	{
		return !m_VersionManagerApplication.f_IsEmpty();
	}

	CAppManagerActor::CRemoteApplicationWithTypeKey::CRemoteApplicationWithTypeKey(CAppManagerCoordinationInterface::CAppInfo const &_AppInfo, bool _bBypassCoordination)
		: CRemoteApplicationKey(_AppInfo)
		, m_UpdateType(_bBypassCoordination ? EDistributedAppUpdateType_Independent : _AppInfo.m_UpdateType)
	{
	}

	CAppManagerActor::CRemoteApplicationWithTypeKey::CRemoteApplicationWithTypeKey(CApplication const &_Application, bool _bBypassCoordination)
		: CRemoteApplicationKey(_Application.m_Settings)
		, m_UpdateType(_Application.f_GetUpdateType(_bBypassCoordination))
	{
	}

	auto CAppManagerActor::CRemoteApplicationWithTypeKey::f_WithoutType() const -> CRemoteApplicationKey const &
	{
		return *this;
	}

	CStr const &CAppManagerActor::CRemoteAppManager::f_GetHostID() const
	{
		return TCMap<CStr, CRemoteAppManager>::fs_GetKey(*this);
	}

	CExceptionPointer CAppManagerActor::CUpdateApplicationState::f_CheckAbort()
	{
		if (m_pApplication->m_bDeleted)
			return DMibErrorInstance("Application has been deleted, aborting").f_ExceptionPointer();

		if (m_bCancel)
			return DMibErrorInstance("Update was cancelled").f_ExceptionPointer();

		// Shutdown doesn't stop an update that began replacing the application files: it saves its state and runs its post-update script, so the
		// application launches with the new files at the next start.
		if (m_bCancelOnAppManagerStop && !m_bReplacingFiles)
			return DMibErrorInstance("AppManager stopped").f_ExceptionPointer();

		return nullptr;
	}

	namespace
	{
		struct CAgentDeploymentSettings
		{
			bool m_bEnvironmentAgent = false;
			bool m_bEnvironmentContainer = false;
			bool m_bEnvironmentLocal = false;
			CStr m_EnvironmentHostID;
			TCOptional<CStr> m_UserGroupNameTransform;
			CStr m_EnvironmentDataRoot;
			CStr m_EnvironmentStateRoot; /// Root of the agent's AppManager state, kept outside the agent directory so that directory can be read-only.
		};

		CAgentDeploymentSettings const &fg_GetAgentDeploymentSettings()
		{
			// Other AppManagers in the environment can inherit environment variables, so identify the agent by the settings beside its
			// executable.
			static CAgentDeploymentSettings s_Settings = []
				{
					CAgentDeploymentSettings Settings;

					try
					{
						CStr SettingsFile = CFile::fs_GetProgramDirectory() / "AppManagerSettings.json";
						if (CFile::fs_FileExists(SettingsFile))
						{
							CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(SettingsFile, true));

							Settings.m_bEnvironmentAgent = Json.f_GetMemberValue("EnvironmentAgent", false).f_Boolean();
							Settings.m_bEnvironmentContainer = Json.f_GetMemberValue("EnvironmentContainer", false).f_Boolean();
							Settings.m_bEnvironmentLocal = Json.f_GetMemberValue("EnvironmentLocal", false).f_Boolean();
							if (auto *pValue = Json.f_GetMember("EnvironmentHostID", EJsonType_String))
								Settings.m_EnvironmentHostID = pValue->f_String();
							if (auto *pValue = Json.f_GetMember("UserGroupNameTransform", EJsonType_String))
								Settings.m_UserGroupNameTransform = pValue->f_String();
							if (auto *pValue = Json.f_GetMember("EnvironmentDataRoot", EJsonType_String))
								Settings.m_EnvironmentDataRoot = pValue->f_String();
							if (auto *pValue = Json.f_GetMember("EnvironmentStateRoot", EJsonType_String))
								Settings.m_EnvironmentStateRoot = pValue->f_String();
						}
					}
					catch (CException const &_Exception)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the deployment settings: {}", _Exception);
					}

					return Settings;
				}
				()
			;

			return s_Settings;
		}

		// Rereads the ticket beside the agent executable on every request because the launching AppManager can replace it while the agent runs.
		TCFuture<CDistributedActorTrustManager::CTrustTicket> fg_ReadAgentConnectTicket()
		{
			CStr Contents;
			{
				auto BlockingActorCheckout = fg_BlockingActor();

				CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
				Contents = co_await
					(
						g_Dispatch(BlockingActorCheckout) / [ConnectFile]() -> CStr
						{
							if (!CFile::fs_FileExists(ConnectFile))
								return {};

							return CFile::fs_ReadStringFromFile(ConnectFile, true);
						}
					)
				;
			}

			if (Contents.f_IsEmpty())
				co_return DMibErrorInstance("No agent connect settings with a connection ticket found");

			CDistributedActorTrustManager::CTrustTicket TrustTicket;
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to parse the agent connect settings");

				CEJsonSorted Json = CEJsonSorted::fs_FromString(Contents);

				CStr Ticket = Json["Ticket"].f_AsString();
				if (Ticket.f_IsEmpty())
					co_return DMibErrorInstance("The agent connect settings contain no connection ticket");

				TrustTicket = CDistributedActorTrustManager::CTrustTicket::fs_FromStringTicket(CStrSecure(Ticket));
			}

			co_return TrustTicket;
		}

		// Commands invoked through the agent executable also construct the app. They must leave the running daemon's socket in place.
		bool fg_IsDaemonRun()
		{
			NContainer::TCVector<CStr> CommandLine;
			NSys::fg_Process_GetCommandLineArgs(CommandLine);

			for (auto &Parameter : CommandLine)
			{
				if (Parameter == "--daemon-run" || Parameter == "-Service" || Parameter == "--daemon-run-debug" || Parameter == "--daemon-run-standalone")
					return true;
			}

			return false;
		}

		CDistributedAppActor_Settings fg_MakeAppManagerSettings()
		{
			auto Settings = CDistributedAppActor_Settings("AppManager").f_AuditCategory("Malterlib/Cloud/AppManager");

			auto &Deployment = fg_GetAgentDeploymentSettings();
			if (Deployment.m_bEnvironmentAgent)
			{
				// VM guest agents start as daemons without a launch-provided server address, so they read the connection settings beside the executable
				if (Settings.m_InterfaceSettings.m_ServerAddress.f_IsEmpty())
				{
					try
					{
						CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
						if (CFile::fs_FileExists(ConnectFile))
						{
							CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(ConnectFile, true));

							Settings.m_InterfaceSettings.m_ServerAddress = Json["Address"].f_AsString();
							Settings.m_InterfaceSettings.m_LaunchID = Json["LaunchID"].f_AsString();

							// Set the guest name before the distributed identity reads it. Only the daemon may rename the guest.
							CStr HostName = Json.f_GetMemberValue("EnvironmentHostName", "").f_AsString();
							if (!HostName.f_IsEmpty() && fg_IsDaemonRun())
								CAppManagerActor::fs_ApplyEnvironmentHostName(HostName);

							NStorage::TCSharedPointer<TCActorFunctor<TCFuture<CDistributedActorTrustManager::CTrustTicket> ()>> pRequestTicket = fg_Construct
								(
									g_ActorFunctor / []
									{
										return fg_ReadAgentConnectTicket();
									}
								)
							;
							Settings.m_InterfaceSettings.m_pRequestTicket = fg_Move(pRequestTicket);
						}
					}
					catch (CException const &_Exception)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to read the agent connect settings: {}", _Exception);
					}
				}

				// The launching AppManager points HOME and TMPDIR into the state root,
				// but nothing creates them inside a fresh environment; child processes
				// like package installs fail without a temporary directory
				for (auto pVariable : {"HOME", "TMPDIR"})
				{
					CStr Directory = fg_GetSys()->f_GetEnvironmentVariable(pVariable);
					if (Directory.f_IsEmpty())
						continue;

					try
					{
						if (!CFile::fs_FileExists(Directory))
							CFile::fs_CreateDirectory(Directory);
					}
					catch (CException const &_Exception)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to create '{}' directory '{}': {}", pVariable, Directory, _Exception);
					}
				}

				// Keep the trust database, logs, state and local sockets under the state root, which a container places in its writable data
				// storage.
				if (!Deployment.m_EnvironmentStateRoot.f_IsEmpty())
				{
					try
					{
						if (!CFile::fs_FileExists(Deployment.m_EnvironmentStateRoot, EFileAttrib_Directory))
							CFile::fs_CreateDirectory(Deployment.m_EnvironmentStateRoot);
					}
					catch (CException const &_Exception)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to create the state root '{}': {}", Deployment.m_EnvironmentStateRoot, _Exception);
					}

					Settings.m_RootDirectory = Deployment.m_EnvironmentStateRoot;
				}
			}

			return Settings;
		}
	}

	CAppManagerActor::CAppManagerActor()
		: CDistributedAppActor(fg_MakeAppManagerSettings())
	{
		auto &Deployment = fg_GetAgentDeploymentSettings();
		mp_bEnvironmentAgent = Deployment.m_bEnvironmentAgent;
		mp_bEnvironmentContainer = Deployment.m_bEnvironmentContainer;
		mp_bEnvironmentLocal = Deployment.m_bEnvironmentLocal;
		mp_EnvironmentHostID = Deployment.m_EnvironmentHostID;
		// The agent uses the same application account names as the host, but resolves their numeric IDs inside the environment.
		if (Deployment.m_UserGroupNameTransform)
			mp_pUniqueUserGroup->m_UserGroupNameTransform = *Deployment.m_UserGroupNameTransform;
		mp_EnvironmentDataRoot = Deployment.m_EnvironmentDataRoot;
		mp_InitialStartupResultFuture = mp_InitialStartupResult.f_Future();

		// Start the VM socket forwarder during construction so the agent can connect to the host during startup.
		if (mp_bEnvironmentAgent && fg_IsDaemonRun())
			fp_StartAgentHostSocketForwarder();
	}

	// A VM guest agent and the applications of its environment reach the environment listen of the host through a socket of the guest
	// that the agent forwards to a virtio socket port of the host. The connect settings that name them are written by the host
	void CAppManagerActor::fp_StartAgentHostSocketForwarder()
	{
		try
		{
			CStr ConnectFile = CFile::fs_GetProgramDirectory() / "AppManagerAgentConnect.json";
			if (!CFile::fs_FileExists(ConnectFile))
				return;

			CEJsonSorted Json = CEJsonSorted::fs_FromString(CFile::fs_ReadStringFromFile(ConnectFile, true), ConnectFile);

			auto *pHostPort = Json.f_GetMember("HostPort", EJsonType_Integer);
			auto *pSocketPath = Json.f_GetMember("SocketPath", EJsonType_String);
			if (!pHostPort || !pSocketPath)
				return;

			int64 HostPort = pHostPort->f_Integer();
			if (HostPort < 0 || HostPort > int64(TCLimitsInt<uint32>::mc_Max))
				DMibError("Host port {} is out of range"_f << HostPort);

			CStr SocketPath = pSocketPath->f_String();
			CDistributedAppActor_Settings::fs_PrepareLocalSocketDirectory(CFile::fs_GetPath(SocketPath));

			mp_AgentHostSocketForwarder = NVirtualization::CGuestHostSocketForwarder::fs_Start(SocketPath, uint32(HostPort));

			DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Forwarding '{}' to port {} of the host", SocketPath, HostPort);
		}
		catch (CException const &_Exception)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Failed to forward the connection to the host: {}", _Exception);
		}
	}

	CAppManagerActor::~CAppManagerActor()
	{
		if (mp_InitialStartupResultFuture.f_IsValid())
			fg_Move(mp_InitialStartupResultFuture).f_DiscardResult();
	}

	TCFuture<void> CAppManagerActor::fp_Destroy()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		if (mp_RebootScheduleTimerSubscrption)
			co_await fg_Exchange(mp_RebootScheduleTimerSubscrption, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot timer subscription");

		// The host monitor is destroyed only with this actor, and a destroy can come without a shutdown, so the package manager runs of its
		// patching end here instead of holding the package manager until then.
		if (mp_HostMonitor)
			mp_HostMonitor(&CHostMonitor::f_EndPatching) > LogError.f_Warning("Failed to end the host patching");

		co_await fg_Move(mp_ChangeNotificationsPermissionsChangedSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy sequencer");
		co_await fg_Move(mp_HostMonitorConfigureSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy host monitor configure sequencer");

		if (mp_SensorRebootPreventionTimerSubscription)
			co_await fg_Exchange(mp_SensorRebootPreventionTimerSubscription, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot prevention timer");

		TCFutureVector<void> SensorRebootPreventionDestroys;

		for (auto &Watch : mp_SensorRebootPreventionWatch)
		{
			if (Watch.m_SensorSubscription)
				fg_Exchange(Watch.m_SensorSubscription, nullptr)->f_Destroy() > SensorRebootPreventionDestroys;
		}

		co_await fg_AllDone(SensorRebootPreventionDestroys).f_Wrap() > LogError.f_Warning("Failed to destroy reboot prevention subscriptions");

		// Cancel host staging transfers and agent-side receives before the distribution manager shuts down. Staged-file cleanup needs the agent
		// connection.
		{
			TCFutureVector<void> Destroys;

			for (auto &pUpdateWeak : mp_RunningUpdates)
			{
				auto pUpdate = pUpdateWeak.f_Lock();
				if (!pUpdate)
					continue;

				if (!pUpdate->m_fStageFinish.f_IsEmpty())
					fg_Move(pUpdate->m_fStageFinish).f_Destroy() > Destroys;

				if (pUpdate->m_StageSend)
					fg_Move(pUpdate->m_StageSend).f_Destroy() > Destroys;

				if (pUpdate->m_AgentStageCleanup)
					fg_Exchange(pUpdate->m_AgentStageCleanup, nullptr)->f_Destroy() > Destroys;
			}

			for (auto &StageReceive : mp_ApplicationStageReceives)
			{
				if (StageReceive.m_Receive)
					fg_Move(StageReceive.m_Receive).f_Destroy() > Destroys;
			}
			mp_ApplicationStageReceives.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy pending application stage transfers");
		}

		co_await CDistributedAppActor::fp_Destroy();

		// Keep the forwarder alive until the distributed app has released its connection to the host.
		if (mp_AgentHostSocketForwarder)
			co_await fg_Move(mp_AgentHostSocketForwarder).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy the host socket forwarder");

		co_return {};
	}

	void CAppManagerActor::fp_OnApplicationAdded(TCSharedPointer<CApplication> const &_pApplication)
	{
		fp_AddKnownHost(CRemoteApplicationKey{_pApplication->m_Settings}, mp_State.m_HostID);

		fp_SendAppToRemoteAppManagers(_pApplication);
		fp_SendAppChange_AddedOrChanged(*_pApplication);

		if (_pApplication->f_IsChildApp())
		{
			// Exclude environment storage and VM images under child applications from the root application's backup.
			if (auto *pParent = mp_Applications.f_FindEqual(_pApplication->m_Settings.m_ParentApplication); pParent && (*pParent)->m_BackupClient)
			{
				fp_RestartApplicationBackup(*pParent)
					> fg_LogError("Malterlib/Cloud/AppManager", "Failed to restart the backup of application '{}'"_f << _pApplication->m_Settings.m_ParentApplication)
				;
			}

			return; // Parent cannot have parents
		}
		auto &NewApplication = *_pApplication;
		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (Application.m_Settings.m_ParentApplication != NewApplication.m_Name)
				continue;
			Application.m_pParentApplication = &NewApplication;
			NewApplication.m_Children.f_Insert(Application);
		}
	}

	void CAppManagerActor::fp_InitApplications()
	{
		for (auto &pApplication : mp_Applications)
		{
			auto &Application = *pApplication;
			if (!Application.m_LastInstalledVersion.m_Platform.f_IsEmpty())
				mp_KnownPlatforms[Application.m_LastInstalledVersion.m_Platform];
			if (Application.f_IsChildApp())
			{
				auto *pParentApplication = mp_Applications.f_FindEqual(Application.m_Settings.m_ParentApplication);
				if (pParentApplication && !(*pParentApplication)->f_IsChildApp())
				{
					Application.m_pParentApplication = &**pParentApplication;
					Application.m_pParentApplication->m_Children.f_Insert(Application);
				}
			}
		}
	}

	void CAppManagerActor::fp_InitialStartupFailed(CExceptionPointer const &_pException)
	{
		if (mp_InitialStartupResult.f_IsSet())
			return;

		mp_InitialStartupResult.f_SetException(_pException);
	}

	TCFuture<void> CAppManagerActor::fp_ReadState()
	{
		bool bChangedDatabase = false;
		auto CaptureScope = co_await g_CaptureExceptions;

		CPendingSelfupdate PendingSelfUpdate;

		mp_PauseReportingForSecondsAtShutdown = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("PauseReportingForSecondsAtShutdown", mp_PauseReportingForSecondsAtShutdown).f_Float();

		if (auto *pUserNameTransform = mp_State.m_ConfigDatabase.m_Data.f_GetMember("UserGroupNameTransform"))
			mp_pUniqueUserGroup->m_UserGroupNameTransform = pUserNameTransform->f_String();

		if (auto *pPendingSelfUpdateProcess = mp_State.m_StateDatabase.m_Data.f_GetMember("PendingSelfUpdateProcess"))
		{
			auto &Pending = *pPendingSelfUpdateProcess;

			PendingSelfUpdate.m_Name = Pending["Name"].f_String();
			PendingSelfUpdate.m_VersionID = CVersionManager::CVersionIDAndPlatform::fs_FromJson(Pending["VersionID"]);
			PendingSelfUpdate.m_VersionTime = Pending["VersionTime"].f_Date();
			PendingSelfUpdate.m_VersionRetrySequence = Pending["VersionRetrySequence"].f_Integer();
			if (auto *pValue = Pending.f_GetMember("StartUpdateTime"))
				PendingSelfUpdate.m_StartUpdateTime = pValue->f_Date();
			if (auto *pValue = Pending.f_GetMember("UniqueUpdateID"))
				PendingSelfUpdate.m_UniqueUpdateID = pValue->f_String();

			// Startup consumes the record. A restart before startup records the result leaves the installed version unfinished, so automatic
			// updates can install it again.
			mp_State.m_StateDatabase.m_Data.f_RemoveMember("PendingSelfUpdateProcess");
			bChangedDatabase = true;
		}

		if (auto pApplication = mp_State.m_StateDatabase.m_Data.f_GetMember("Applications"))
		{
			for (auto &ApplicationEntry : pApplication->f_Object())
			{
				CStr const &Name = ApplicationEntry.f_Name();
				auto &ApplicationJson = ApplicationEntry.f_Value();

				auto &Application = *(mp_Applications[Name] = fg_Construct(Name, this));

				auto &Settings = Application.m_Settings;

				Settings.m_Executable = ApplicationJson["Executable"].f_String();
				Settings.m_RunAsUser = ApplicationJson["RunAsUser"].f_String();
#ifdef DPlatformFamily_Windows
				if (auto pValue = ApplicationJson.f_GetMember("RunAsUserPassword", EJsonType_String))
					Settings.m_RunAsUserPassword = pValue->f_String();
#endif
				Settings.m_RunAsGroup = ApplicationJson["RunAsGroup"].f_String();

				if (auto pValue = ApplicationJson.f_GetMember("RunAsUserHasShell", EJsonType_Boolean))
					Settings.m_bRunAsUserHasShell = pValue->f_Boolean();

				if (auto *pValue = ApplicationJson.f_GetMember("OSDependencies", EJsonType_Object))
				{
					for (auto &Selector : pValue->f_Object())
					{
						auto &Packages = Settings.m_OSDependencies[Selector.f_Name()];
						for (auto &Package : Selector.f_Value().f_Array())
							Packages.f_Insert(Package.f_String());
					}
				}

				if (auto *pValue = ApplicationJson.f_GetMember("Backup"))
				{
					auto &BackupJson = *pValue;

					if (BackupJson["IncludeWildcards"].f_IsArray())
					{
						for (auto &Wildcard : BackupJson["IncludeWildcards"].f_Array())
							Settings.m_Backup_IncludeWildcards[Wildcard.f_String()];
					}
					else
					{
						for (auto &Wildcard : BackupJson["IncludeWildcards"].f_Object())
						{
							auto &Destination = Settings.m_Backup_IncludeWildcards[Wildcard.f_Name()];
							if (Wildcard.f_Value().f_IsNull())
								Destination = CDirectoryManifestConfig::CDestination{};
							else
								Destination = Wildcard.f_Value().f_String();
						}
					}
					for (auto &Wildcard : BackupJson["ExcludeWildcards"].f_Array())
						Settings.m_Backup_ExcludeWildcards[Wildcard.f_String()];
					for (auto &Wildcard : BackupJson["AddSyncFlagsWildcards"].f_Object())
						Settings.m_Backup_AddSyncFlagsWildcards[Wildcard.f_Name()] = CDirectoryManifestFile::fs_ParseSyncFlags(Wildcard.f_Value());
					for (auto &Wildcard : BackupJson["RemoveSyncFlagsWildcards"].f_Object())
						Settings.m_Backup_RemoveSyncFlagsWildcards[Wildcard.f_Name()] = CDirectoryManifestFile::fs_ParseSyncFlags(Wildcard.f_Value());

					Settings.m_Backup_NewBackupInterval = CTimeSpanConvert::fs_CreateSpanFromHours(BackupJson["NewBackupIntervalHours"].f_Float());
					Settings.m_bBackupEnabled = BackupJson["Enabled"].f_Boolean();
				}

				if (auto pValue = ApplicationJson.f_GetMember("DistributedApp", EJsonType_Boolean))
					Settings.m_bDistributedApp = pValue->f_Boolean();
				for (auto &Parameter : ApplicationJson["Parameters"].f_Array())
					Settings.m_ExecutableParameters.f_Insert(Parameter.f_String());
				for (auto &File : ApplicationJson["Files"].f_Array())
					Application.m_Files.f_Insert(File.f_String());
				Settings.m_EncryptionStorage = ApplicationJson["EncryptionStorage"].f_String();
				if (auto pValue = ApplicationJson.f_GetMember("EncryptionFileSystem", EJsonType_String))
					Settings.m_EncryptionFileSystem = pValue->f_String();
				else if (!Settings.m_EncryptionStorage.f_IsEmpty())
					Settings.m_EncryptionFileSystem = "zfs";
				if (auto pValue = ApplicationJson.f_GetMember("ParentApplication", EJsonType_String))
					Settings.m_ParentApplication = pValue->f_String();
				if (auto pValue = ApplicationJson.f_GetMember("VersionManagerApplication", EJsonType_String))
					Settings.m_VersionManagerApplication = pValue->f_String();
				if (auto pValue = ApplicationJson.f_GetMember("LastInstalledVersion", EJsonType_Object))
					Application.m_LastInstalledVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				// An earlier AppManager could install a version without a time. Update selection orders versions by time, so such a version
				// gets the earliest time, which keeps it older than every offered build, as that AppManager took it. No build is published with
				// the earliest time, so it doesn't match an offered build. An explicit update that failed before it got the time of its version
				// is loaded with that time too, so after a restart the failed-version field leaves it out like other failed attempts that aren't
				// newer than the installed build; its error stays recorded. The information of an absent version, like the installed version of
				// an application without a package, keeps its absent time.
				auto fVersionInfoFromJson = [](auto const &_Json, CVersionManager::CVersionIDAndPlatform const &_Version)
					{
						auto VersionInfo = CVersionManager::CVersionInformation::fs_FromJson(_Json);
						if (!VersionInfo.m_Time.f_IsValid() && _Version.f_IsValid())
							VersionInfo.m_Time = CTimeConvert::fs_FromUnixMilliseconds(0);
						return VersionInfo;
					}
				;

				if (auto pValue = ApplicationJson.f_GetMember("LastInstalledVersionInfo", EJsonType_Object))
					Application.m_LastInstalledVersionInfo = fVersionInfoFromJson(*pValue, Application.m_LastInstalledVersion);

				// An earlier AppManager records a self-update without a version from a package without version info and without a time for an
				// explicit version. Such a record names no build of its own, so it is reported against the build that AppManager saved as
				// installed before the restart, also when that AppManager didn't read the version of a package it installed from file and kept the
				// previous build there. A record with the time of an offer that the version manager replaced under the same ID before the download
				// is matched by that ID and time like any other, since builds have no identity beyond them.
				if (PendingSelfUpdate.m_Name == Name && (!PendingSelfUpdate.m_VersionID.f_IsValid() || !PendingSelfUpdate.m_VersionTime.f_IsValid()))
				{
					PendingSelfUpdate.m_VersionID = Application.m_LastInstalledVersion;
					PendingSelfUpdate.m_VersionTime = Application.m_LastInstalledVersionInfo.m_Time;
					PendingSelfUpdate.m_VersionRetrySequence = Application.m_LastInstalledVersionInfo.m_RetrySequence;
					PendingSelfUpdate.m_bVersionFromInstalled = true;
				}

				if (auto pValue = ApplicationJson.f_GetMember("LastInstalledVersionFinished", EJsonType_Object))
					Application.m_LastInstalledVersionFinished = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				else
					Application.m_LastInstalledVersionFinished = Application.m_LastInstalledVersion;

				if (auto pValue = ApplicationJson.f_GetMember("LastInstalledVersionInfoFinished", EJsonType_Object))
					Application.m_LastInstalledVersionInfoFinished = fVersionInfoFromJson(*pValue, Application.m_LastInstalledVersionFinished);
				else
					Application.m_LastInstalledVersionInfoFinished = Application.m_LastInstalledVersionInfo;

				if (auto pValue = ApplicationJson.f_GetMember("LastTriedInstalledVersion", EJsonType_Object))
					Application.m_LastTriedInstalledVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				if (auto pValue = ApplicationJson.f_GetMember("LastTriedInstalledVersionInfo", EJsonType_Object))
					Application.m_LastTriedInstalledVersionInfo = fVersionInfoFromJson(*pValue, Application.m_LastTriedInstalledVersion);
				if (auto pValue = ApplicationJson.f_GetMember("LastTriedInstalledVersionError", EJsonType_String))
					Application.m_LastTriedInstalledVersionError = pValue->f_String();
				if (auto pValue = ApplicationJson.f_GetMember("LowPortExecutablesToGrant", EJsonType_Object))
				{
					for (auto &Member : pValue->f_Object())
					{
						if (Member.f_Value().f_IsString())
							Application.m_LowPortExecutablesToGrant[Member.f_Name()] = Member.f_Value().f_String();
					}
				}

				// Every version that version managers have offered has a time, so an offer that an earlier AppManager saved has one too.
				if (auto pValue = ApplicationJson.f_GetMember("NewestUnconditionalVersion", EJsonType_Object))
					Application.m_NewestUnconditionalVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				if (auto pValue = ApplicationJson.f_GetMember("NewestUnconditionalVersionInfo", EJsonType_Object))
					Application.m_NewestUnconditionalVersionInfo = CVersionManager::CVersionInformation::fs_FromJson(*pValue);

				if (auto pValue = ApplicationJson.f_GetMember("WantVersion", EJsonType_Object))
					Application.m_WantVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				if (auto pValue = ApplicationJson.f_GetMember("WantVersionInfo", EJsonType_Object))
					Application.m_WantVersionInfo = CVersionManager::CVersionInformation::fs_FromJson(*pValue);

				if (auto pValue = ApplicationJson.f_GetMember("LastFailedInstalledVersionFailureStage", EJsonType_Integer))
					Application.m_LastFailedInstalledVersionFailureStage = (EUpdateStage)pValue->f_Integer();
				else
					Application.m_LastFailedInstalledVersionFailureStage = EUpdateStage::EUpdateStage_Failed;

				// When persisted state lacks the migrated version, use the installed version for a different attempt, a matching pending
				// self-update, or a failure stage before state save or from startup through completion. Otherwise use the last finished version,
				// including when a matching attempt has no recorded failure stage. A retry that failed before saving its files leaves the
				// earlier attempt counted as migrated. Persisted state records only the last failure stage, so a post-update script that
				// finishes after cancellation still counts as unfinished. Without a recorded failure, the state can't tell whether an update that
				// stopped after saving its files ran its post-update script, so the installed version counts as migrated.
				bool bFailureOfInstalledVersion
					= Application.m_LastTriedInstalledVersion == Application.m_LastInstalledVersion
					&& Application.m_LastTriedInstalledVersionInfo.m_Time == Application.m_LastInstalledVersionInfo.m_Time
					&& Application.m_LastTriedInstalledVersionInfo.m_RetrySequence == Application.m_LastInstalledVersionInfo.m_RetrySequence
				;
				// The self-update's post-update script runs before the restart that completes the update.
				bool bPendingSelfUpdateOfInstalledVersion
					= PendingSelfUpdate.m_Name == Name
					&& PendingSelfUpdate.m_VersionID == Application.m_LastInstalledVersion
					&& PendingSelfUpdate.m_VersionTime == Application.m_LastInstalledVersionInfo.m_Time
				;
				bool bInstalledVersionMigrated
					= !bFailureOfInstalledVersion
					|| bPendingSelfUpdateOfInstalledVersion
					|| Application.m_LastFailedInstalledVersionFailureStage < EUpdateStage::EUpdateStage_SaveApplicationState
					||
					(
						Application.m_LastFailedInstalledVersionFailureStage >= EUpdateStage::EUpdateStage_StartNewApp
						&& Application.m_LastFailedInstalledVersionFailureStage <= EUpdateStage::EUpdateStage_Finished
					)
				;

				if (auto pValue = ApplicationJson.f_GetMember("LastMigratedVersion", EJsonType_Object))
					Application.m_LastMigratedVersion = CVersionManager::CVersionIDAndPlatform::fs_FromJson(*pValue);
				else
					Application.m_LastMigratedVersion = bInstalledVersionMigrated ? Application.m_LastInstalledVersion : Application.m_LastInstalledVersionFinished;

				if (auto pValue = ApplicationJson.f_GetMember("LastMigratedVersionInfo", EJsonType_Object))
					Application.m_LastMigratedVersionInfo = fVersionInfoFromJson(*pValue, Application.m_LastMigratedVersion);
				else
					Application.m_LastMigratedVersionInfo = bInstalledVersionMigrated ? Application.m_LastInstalledVersionInfo : Application.m_LastInstalledVersionInfoFinished;

				if
				(
					Application.m_LastTriedInstalledVersion != Application.m_LastInstalledVersionFinished
					|| Application.m_LastTriedInstalledVersionInfo.m_Time != Application.m_LastInstalledVersionInfoFinished.m_Time
					|| Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != Application.m_LastInstalledVersionInfoFinished.m_RetrySequence
				)
				{
					if
					(
						(
							Name != PendingSelfUpdate.m_Name
							|| Application.m_LastTriedInstalledVersion != PendingSelfUpdate.m_VersionID
							|| Application.m_LastTriedInstalledVersionInfo.m_Time != PendingSelfUpdate.m_VersionTime
							|| Application.m_LastTriedInstalledVersionInfo.m_RetrySequence != PendingSelfUpdate.m_VersionRetrySequence
						)
						&& (Application.m_LastFailedInstalledVersionFailureStage > EUpdateStage::EUpdateStage_DownloadVersion)
					)
					{
						Application.m_LastFailedInstalledVersion = Application.m_LastTriedInstalledVersion;
						Application.m_LastFailedInstalledVersionTime = Application.m_LastTriedInstalledVersionInfo.m_Time;
						Application.m_LastFailedInstalledVersionRetrySequence = Application.m_LastTriedInstalledVersionInfo.m_RetrySequence;
					}
				}

				if (auto pValue = ApplicationJson.f_GetMember("AutoUpdate", EJsonType_Boolean))
					Settings.m_bAutoUpdate = pValue->f_Boolean();

				{
					auto pValue = ApplicationJson.f_GetMember("UpdateTags", EJsonType_Array);
					if (!pValue)
						pValue = ApplicationJson.f_GetMember("AutoUpdateTags", EJsonType_Array);

					if (pValue)
					{
						for (auto &Tag : pValue->f_Array())
							Settings.m_UpdateTags[Tag.f_String()];
					}
				}

				{
					auto pValue = ApplicationJson.f_GetMember("UpdateBranches", EJsonType_Array);
					if (!pValue)
						pValue = ApplicationJson.f_GetMember("AutoUpdateBranches", EJsonType_Array);

					if (pValue)
					{
						for (auto &Tag : pValue->f_Array())
							Settings.m_UpdateBranches[Tag.f_String()];
					}
				}
				if (auto pValue = ApplicationJson.f_GetMember("UpdateScripts", EJsonType_Object))
				{
					Settings.m_UpdateScripts.m_PreUpdate = (*pValue)["PreUpdate"].f_String();
					Settings.m_UpdateScripts.m_PostUpdate = (*pValue)["PostUpdate"].f_String();
					Settings.m_UpdateScripts.m_PostLaunch = (*pValue)["PostLaunch"].f_String();
					Settings.m_UpdateScripts.m_OnError = (*pValue)["OnError"].f_String();
				}
				if (auto pValue = ApplicationJson.f_GetMember("SelfUpdateSource", EJsonType_Boolean))
					Settings.m_bSelfUpdateSource = pValue->f_Boolean();
				if (auto pValue = ApplicationJson.f_GetMember("UpdateGroup", EJsonType_String))
					Settings.m_UpdateGroup = pValue->f_String();
				if (auto pRegisterInfo = ApplicationJson.f_GetMember("RegisterInfo", EJsonType_Object))
				{
					if (auto pValue = pRegisterInfo->f_GetMember("UpdateType", EJsonType_Integer))
						Application.m_RegisterInfo.m_UpdateType = (EDistributedAppUpdateType)pValue->f_Integer();
					if (auto pValue = pRegisterInfo->f_GetMember("ResourcesFiles", EJsonType_Integer))
						Application.m_RegisterInfo.m_Resources_Files = pValue->f_Integer();
					if (auto pValue = pRegisterInfo->f_GetMember("ResourcesFilesPerProcess", EJsonType_Integer))
						Application.m_RegisterInfo.m_Resources_FilesPerProcess = pValue->f_Integer();
					if (auto pValue = pRegisterInfo->f_GetMember("ResourcesThreads", EJsonType_Integer))
						Application.m_RegisterInfo.m_Resources_Threads = pValue->f_Integer();
					if (auto pValue = pRegisterInfo->f_GetMember("ResourcesProcesses", EJsonType_Integer))
						Application.m_RegisterInfo.m_Resources_Processes = pValue->f_Integer();
					if (auto pValue = pRegisterInfo->f_GetMember("ResourcesMaxMapCount", EJsonType_Integer))
						Application.m_RegisterInfo.m_Resources_MaxMapCount = pValue->f_Integer();
				}
				if (auto pValue = ApplicationJson.f_GetMember("AssociatedHostID", EJsonType_String))
					Application.m_AssociatedHostID = pValue->f_String();
				if (auto pValue = ApplicationJson.f_GetMember("Dependencies", EJsonType_Array))
				{
					for (auto &Tag : pValue->f_Array())
						Settings.m_Dependencies[Tag.f_String()];
				}
				if (auto pValue = ApplicationJson.f_GetMember("StopOnDependencyFailure", EJsonType_Boolean))
					Settings.m_bStopOnDependencyFailure = pValue->f_Boolean();
				if (auto pValue = ApplicationJson.f_GetMember("PreventLaunchUser", EJsonType_Boolean))
					Application.m_bPreventLaunch_User = pValue->f_Boolean();
				if (auto pValue = ApplicationJson.f_GetMember("PreventLaunchUpdate", EJsonType_Boolean))
					Application.m_bPreventLaunch_Update = pValue->f_Boolean();
				if (auto pValue = ApplicationJson.f_GetMember("AppManagerVersion", EJsonType_Integer))
					Settings.m_AppManagerVersion = pValue->f_Integer();
				else
					Settings.m_AppManagerVersion = 0;

				if (auto pValue = ApplicationJson.f_GetMember("LaunchInProcess", EJsonType_Boolean))
					Settings.m_bLaunchInProcess = pValue->f_Boolean();

				if (auto pValue = ApplicationJson.f_GetMember("LaunchEnvironment", EJsonType_String))
					Settings.m_LaunchEnvironment = pValue->f_String();

				CRemoteApplicationKey RemoteKey{Settings};
				if (RemoteKey.f_TracksKnownHosts())
				{
					mp_KnownRemoteApplications[RemoteKey][mp_State.m_HostID];

					// The state of an earlier AppManager can lack the own host under the group of the application, and the host stays a known host
					// of the group after the application leaves it only when the state has it.
					auto &KnownHostsState = mp_State.m_StateDatabase.m_Data["KnownRemoteApplications"][RemoteKey.m_Group][RemoteKey.m_VersionManagerApplication];
					if (!KnownHostsState.f_GetMember(mp_State.m_HostID))
					{
						KnownHostsState[mp_State.m_HostID] = true;
						bChangedDatabase = true;
					}
				}
			}
		}

		if (auto *pKnownRemoteHosts = mp_State.m_StateDatabase.m_Data.f_GetMember("KnownRemoteApplications", EJsonType_Object))
		{
			TCVector<CStr> EmptyGroups;
			for (auto &Group : pKnownRemoteHosts->f_Object())
			{
				CRemoteApplicationKey RemoteKey;
				RemoteKey.m_Group = Group.f_Name();

				// Hosts saved under an empty version manager application, as an earlier AppManager did, would hold unrelated updates.
				if (Group.f_Value().f_RemoveMember(""))
				{
					bChangedDatabase = true;
					if (Group.f_Value().f_Object().f_IsEmpty())
					{
						EmptyGroups.f_Insert(Group.f_Name());
						continue;
					}
				}

				for (auto &Application : Group.f_Value().f_Object())
				{
					RemoteKey.m_VersionManagerApplication = Application.f_Name();

					for (auto &KnownHost : Application.f_Value().f_Object())
						mp_KnownRemoteApplications[RemoteKey][KnownHost.f_Name()];
				}
			}

			for (auto &Group : EmptyGroups)
				pKnownRemoteHosts->f_RemoveMember(Group);
		}

		fp_ReadEnvironmentsState();

		if (!PendingSelfUpdate.m_Name.f_IsEmpty())
			fp_StartPendingSelfUpdateReporting(PendingSelfUpdate);

		if (bChangedDatabase)
			co_await fp_SaveStateDatabase();

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_KeyManagersUpdated()
	{
		fp_UpdateApplicationDependencies();
		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_InitApp()
	{
		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (mp_State.m_bStoppingApp || f_IsDestroyed())
						return DMibErrorInstance("Startup aborted");
					return {};
				}
			)
		;

		co_await (fp_SetupDatabase() % "Failed to setup database");

		co_await fp_InitSensor();
		co_await fp_InitLog();

		// Containers keep /run across restarts. Clear any pending reboot markers so an installed update does not request another restart on
		// every start.
		if (mp_bEnvironmentAgent && mp_bEnvironmentContainer)
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout) / []()
					{
						for (auto &File : {CStr("/run/reboot-required"), CStr("/run/reboot-required.pkgs"), CStr("/var/run/reboot-required"), CStr("/var/run/reboot-required.pkgs")})
						{
							if (CFile::fs_FileExists(File))
								CFile::fs_DeleteFile(File);
						}
					}
				)
				.f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to remove the reboot markers of the container")
			;
		}

		// A persisted restart request counts toward the loop guard even if the environment did not restart.
		if (mp_bEnvironmentAgent)
		{
			if (auto *pPending = mp_State.m_StateDatabase.m_Data.f_GetMember("PendingHostMonitorReboot", EEJsonType_Date))
			{
				CTime PendingTime = pPending->f_Date();
				mp_State.m_StateDatabase.m_Data["LastHostMonitorReboot"] = PendingTime;
				mp_State.m_StateDatabase.m_Data.f_RemoveMember("PendingHostMonitorReboot");
				co_await mp_State.m_StateDatabase.f_Save().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to save the environment restart");
			}
		}

		// An environment agent initializes its host monitor when the host sends the inherited update settings after connecting.
		if (!mp_bEnvironmentAgent)
		{
			CEJsonSorted AutoUpdateConfig;
			if (auto pAutoUpdate = mp_State.m_ConfigDatabase.m_Data.f_GetMember("AutoUpdate", EJsonType_Object))
				AutoUpdateConfig = CEJsonSorted::fs_FromCompatible(*pAutoUpdate);

			co_await fp_InitHostMonitor(fg_Move(AutoUpdateConfig));
		}

		co_await fp_ReadState();

		if (!mp_bEnvironmentAgent)
			co_await fp_RebootPrevention_WatchInitialSensors();

		// The host calculates limits from application registrations. VM guests retain their own defaults. This run is outside the one-at-a-time
		// guard of fp_UpdateLimits, as on master, so its older totals can be written after those of a registration during it, until the next
		// change.
		if (mp_bEnvironmentAgent)
			co_await fp_PublishAppInterface();
		else
			co_await (fp_PublishAppInterface() + fp_SetupLimits());

		// Attempt to kill leftover host processes in the environment directories before launching new agents. No such process can run from
		// unmounted encrypted storage.
		{
			TCVector<CStr> EnvironmentDirectories;
			EnvironmentDirectories.f_Insert(mp_State.m_RootDirectory / mcp_pEnvironmentStorageDirectory);
			for (auto &pEnvironment : mp_Environments)
			{
				if (!pEnvironment->m_Settings.m_ParentApplication.f_IsEmpty())
					EnvironmentDirectories.f_Insert(fp_GetEnvironmentStorageDirectory(*pEnvironment));
			}

			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActorCheckout) / [EnvironmentDirectories = fg_Move(EnvironmentDirectories)]()
					{
						for (auto &EnvironmentDirectory : EnvironmentDirectories)
						{
							if (CFile::fs_FileExists(EnvironmentDirectory, EFileAttrib_Directory))
								CProcessLaunch::fs_KillProcessesInDirectory("*", {}, EnvironmentDirectory, 10.0);
						}
					}
				)
				.f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to kill stale environment agents")
			;
		}

		fp_InitApplications();
		fp_UpdateApplicationDependencies();

		CLogError LogError("Malterlib/Cloud/AppManager");

		if (!mp_bEnvironmentAgent)
		{
			fp_PublishCoordinationInterface() > LogError("Failed to publish coordination interface");
			fp_SubscribeCoordinationInterface() > LogError("Failed to subscribe to coordination interface");
		}

		co_await (fp_SetupAppManagerInterfacePermissions() % "Failed to setup permissions");
		co_await (fp_PublishAppManagerInterface() % "Failed to publish app manager interface");

		// Share the interface with the trusted host in the agent's registration request. Publishing it would let every connected host launch
		// processes as the agent's user.
		mp_EnvironmentInterface.f_Construct(mp_State.m_DistributionManager, this);
		co_await (mp_EnvironmentHostInterface.f_Publish<CAppManagerEnvironmentHostInterface>(mp_State.m_DistributionManager, this) % "Failed to publish environment host interface");

		if (mp_bEnvironmentAgent)
		{
			co_await (fp_RegisterWithEnvironmentHost() % "Failed to register with environment host");

			co_return {};
		}

		auto [KeySubscription, VersionSubscription, CloudSubscription] = co_await
			(
				mp_State.m_TrustManager->f_SubscribeTrustedActors<CKeyManager>()
				+ mp_State.m_TrustManager->f_SubscribeTrustedActors<CVersionManager>()
				+ mp_State.m_TrustManager->f_SubscribeTrustedActors<CCloudManager>()
			)
		;

		mp_KeyManagerSubscription = fg_Move(KeySubscription);
		co_await mp_KeyManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CKeyManager> _KeyManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_KeyManagersUpdated();
					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _KeyManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_KeyManagersUpdated();

					co_return {};
				}
			)
		;

		mp_VersionManagerSubscription = fg_Move(VersionSubscription);
		co_await mp_VersionManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CVersionManager> _VersionManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Version manager added {}", _ActorInfo.m_HostInfo);

					co_await fp_VersionManagerAdded(_VersionManager, _ActorInfo);

					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _VersionManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Debug, "Version manager removed {}", _ActorInfo.m_HostInfo);

					fp_VersionManagerRemoved(_VersionManager);

					co_return {};
				}
			)
		;

		mp_CloudManagerSubscription = fg_Move(CloudSubscription);
		co_await mp_CloudManagerSubscription.f_OnActor
			(
				g_ActorFunctor / [this](TCDistributedActor<CCloudManager> _CloudManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_CloudManagerAdded(_CloudManager, _ActorInfo);
					co_return {};
				}
				, g_ActorFunctor / [this](TCWeakDistributedActor<CActor> _CloudManager, CTrustedActorInfo _ActorInfo) -> TCFuture<void>
				{
					co_await fp_CloudManagerRemoved(_CloudManager).f_Wrap() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to remove cloud manager");

					co_return {};
				}
				, "CloudManager"
				, "Failed to handle '{}' for cloud manager"
			)
		;

		co_await (fp_SetupDatabaseCleanup() % "Failed to setup database cleanup");

		// Start all autostart environments that were not stopped manually, including those with a parent application. A parent's closed
		// encrypted storage defers its environment until fp_AutoStartEnvironments runs when the storage opens. An environment whose start by
		// the dependency pass failed waits for its failed-start delay, after which the dependency pass starts it again.
		for (auto &pEnvironment : mp_Environments)
		{
			if (pEnvironment->m_Settings.m_bAutoStart && !pEnvironment->m_bStoppedManually && !pEnvironment->m_nAutoStartDelays)
				fp_EnsureEnvironmentStarted(pEnvironment) > LogError("Failed to auto-start environment");
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_StartApp(NEncoding::CEJsonSorted const _Params)
	{
		CStr Environment = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("Environment", "").f_String();

		if (Environment)
		{
			mp_SensorMetadata["Environment"] = Environment;
			mp_LogMetadata["Environment"] = Environment;
		}

		mp_bLogLaunchesToStdErr = _Params["LogLaunchesToStdErr"].f_Boolean();
		if (auto pValue = _Params.f_GetMember("HostMonitorInterval"))
			mp_HostMonitorInterval = pValue->f_Float();
		else
			mp_HostMonitorInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorInterval", mp_HostMonitorInterval).f_Float();

		DMibFastCheck(!mp_HostMonitorInterval.f_IsInvalid());
		if (mp_HostMonitorInterval != 0.0 && mp_HostMonitorInterval < CHostMonitor::mc_MinimumHostMonitorInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorInterval
					, mp_HostMonitorInterval
				)
			;
			mp_HostMonitorInterval = CHostMonitor::mc_MinimumHostMonitorInterval;
		}

		if (auto pValue = _Params.f_GetMember("HostMonitorPatchInterval"))
			mp_HostMonitorPatchInterval = pValue->f_Float();
		else
			mp_HostMonitorPatchInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorPatchInterval", mp_HostMonitorPatchInterval).f_Float();

		mp_bEnableApplicationStatusSensors = _Params["EnableApplicationStatusSensors"].f_Boolean();
		mp_bEnableEncryptionStatusSensors = _Params["EnableEncryptionStatusSensors"].f_Boolean();

		DMibFastCheck(!mp_HostMonitorPatchInterval.f_IsInvalid());
		if (mp_HostMonitorPatchInterval != 0.0 && mp_HostMonitorPatchInterval < CHostMonitor::mc_MinimumHostMonitorPatchInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorPatchInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorPatchInterval
					, mp_HostMonitorPatchInterval
				)
			;
			mp_HostMonitorPatchInterval = CHostMonitor::mc_MinimumHostMonitorPatchInterval;
		}

		if (auto pValue = _Params.f_GetMember("HostMonitorMemoryInterval"))
			mp_HostMonitorMemoryInterval = pValue->f_Float();
		else
			mp_HostMonitorMemoryInterval = mp_State.m_ConfigDatabase.m_Data.f_GetMemberValue("HostMonitorMemoryInterval", mp_HostMonitorMemoryInterval).f_Float();

		if (mp_HostMonitorMemoryInterval != 0.0 && mp_HostMonitorMemoryInterval < CHostMonitor::mc_MinimumHostMonitorMemoryInterval)
		{
			DMibLogWithCategory
				(
					Malterlib/Cloud/AppManager
					, Warning
					, "Limited HostMonitorMemoryInterval to {} seconds as this is the lowest supported"
					, CHostMonitor::mc_MinimumHostMonitorMemoryInterval
					, mp_HostMonitorMemoryInterval
				)
			;
			mp_HostMonitorMemoryInterval = CHostMonitor::mc_MinimumHostMonitorMemoryInterval;
		}

		mp_AutoUpdateDelay = _Params["AutoUpdateDelay"].f_Float();
		mp_UpdateNotificationTimeout = _Params["UpdateNotificationTimeout"].f_Float();

		// The timeout runs on timers, which need at least a millisecond
		if (mp_UpdateNotificationTimeout.f_IsInvalid() || mp_UpdateNotificationTimeout < 0.001)
		{
			CExceptionPointer pException = DMibErrorInstance("--update-notification-timeout must be at least 0.001 seconds");
			fp_InitialStartupFailed(pException);
			co_return pException;
		}

		mp_KnownPlatforms[DMalterlibCloudPlatform];

		auto InitResult = co_await fp_InitApp().f_Wrap();

		if (!InitResult)
			fp_InitialStartupFailed(InitResult.f_GetException());

		co_return fg_Move(InitResult);
	}

	TCFuture<void> CAppManagerActor::fp_PauseReporting()
	{
		if (mp_PauseReportingForSecondsAtShutdown.f_IsNan())
			co_return {};

		TCFutureVector<void> Results;

		for (auto &CloudManager : mp_CloudManagers)
		{
			if (!CloudManager.m_AppManagerCloudManagerInterface)
				continue;

			CloudManager.m_AppManagerCloudManagerInterface.f_CallActor(&CAppManagerCloudManagerInterface::f_PauseReporting)(mp_PauseReportingForSecondsAtShutdown) > Results;
		}

		co_await fg_AllDone(Results);

		co_return {};
	}

	namespace
	{
		// The graceful stops of container and VM environments need the agent connections, which the distribution manager ends when the
		// kill-hosts timeout of the shutdown expires, so environments still running this long before that are force-stopped.
		constexpr fp64 gc_ShutdownGuestForceStopMarginSeconds = 15.0;
		constexpr fp64 gc_ShutdownPauseReportingSeconds = 10.0;
	}

	// Stops the environments, and force-stops the container and VM environments that still run after _ForceStopAfter seconds. The force-stop
	// detaches their agents, which ends the guest calls the stops wait for.
	TCFuture<void> CAppManagerActor::fp_StopEnvironmentsAtShutdown(fp64 _ForceStopAfter)
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		CActorSubscription ForceStopTimer;
		TCFuture<void> ForceStop;
		{
			// Timers need at least a millisecond
			auto TimeoutAbortable = co_await fg_TimeoutAbortable(fg_Max(_ForceStopAfter, 0.001));
			ForceStopTimer = fg_Move(TimeoutAbortable.m_Subscription);
			ForceStop = fp_ForceStopGuestEnvironmentsAfter(fg_Move(TimeoutAbortable.m_Future));
		}

		{
			TCFutureVector<void> EnvironmentStops;
			for (auto &pEnvironment : mp_Environments)
				fp_StopEnvironmentInternal(pEnvironment) > EnvironmentStops;

			co_await fg_AllDone(EnvironmentStops).f_Wrap() > LogError.f_Warning("Failed to stop environments");
		}

		co_await ForceStopTimer->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy the environment force-stop timer");
		co_await fg_Move(ForceStop).f_Wrap() > LogError.f_Warning("Failed to force-stop environments");

		co_return {};
	}

	// Shutdown ends within the kill-hosts timeout of the distributed app, 90 seconds, so that the service manager doesn't kill the AppManager,
	// and with it the VMs it hosts. It aborts work in progress instead of waiting for it: guest deferrals bound host reboots and environment
	// restarts, not the shutdown.
	TCFuture<void> CAppManagerActor::fp_StopApp()
	{
		CLogError LogError("Malterlib/Cloud/AppManager");

		NTime::CStopwatch ShutdownStopwatch(true);

		mp_bStoppingApp = true;

		// Running updates end before the subscriptions do, so they don't wait for subscribers to handle their notifications. They are cancelled
		// first, so that an update the release lets go on stops at its next check instead of starting to replace files. An update that already
		// began replacing them ignores the cancellation: it saves its state and runs its post-update script, and one that launches its new build
		// holds mp_pCanDestroy, which shutdown waits for below, so it finishes its launch and post-launch stage. A cancelled update that hasn't
		// begun replacing files fails at its stage, as master's cancellation at shutdown does: automatic updates don't retry that build, and an
		// application that the update stopped stays blocked from launching until an update or a start command.
		for (auto &pUpdateWeak : mp_RunningUpdates)
		{
			if (auto pUpdate = pUpdateWeak.f_Lock())
				pUpdate->m_bCancelOnAppManagerStop = true;
		}

		fp_ReleaseUpdateNotificationWaits();

		// Package installs and image pulls end with their process trees, and later ones are refused.
		for (auto &LaunchActor : mp_LaunchesEndedAtShutdown)
			fg_TempCopy(LaunchActor)(&CProcessLaunchActor::f_TerminateProcessTree) > LogError.f_Warning("Failed to end a process launch at shutdown");

		// Starts of the Colima VM stop waiting for it and for the image pulls that use it, which end above.
		{
			auto UnusedWaits = fg_Move(mp_OnColimaSystemUnused);
			for (auto &Promise : UnusedWaits)
				Promise.f_SetException(DMibErrorInstance("The AppManager is shutting down"));

			auto ReadyWaits = fg_Move(mp_OnColimaSystemReady);
			for (auto &Promise : ReadyWaits)
				Promise.f_SetException(DMibErrorInstance("The AppManager is shutting down"));
		}

		// Refuse new agent updates and file applies, also those of operations in progress. The environment stops below end the guest work that
		// runs. Encryption closes that wait for the host stagings of an environment wait again, until the graceful deadline.
		for (auto &pEnvironment : mp_Environments)
		{
			++pEnvironment->m_nGuestWorkClosed;

			auto StagingWaits = fg_Move(pEnvironment->m_OnHostStagingsEnded);
			for (auto &Promise : StagingWaits)
				Promise.f_SetResult();
		}

		// Shutdown ends the version downloads instead of waiting for them, and downloads that start afterwards are refused. An update whose
		// download ends this way fails at the download stage, which automatic updates retry.
		for (auto &Download : mp_Downloads)
		{
			TCActor<CFileTransferReceive> Receive = Download.m_DownloadVersionReceive;
			Download.m_ReceiveDestroy = fg_Move(Receive).f_Destroy();
		}

		if (mp_RebootScheduleTimerSubscrption)
			co_await fg_Exchange(mp_RebootScheduleTimerSubscrption, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy reboot timer subscription");

		co_await fp_PauseReporting().f_Timeout(gc_ShutdownPauseReportingSeconds, "Timed out pausing reporting at shutdown").f_Wrap()
			> LogError.f_Warning("Failed to pause reporting at shutdown")
		;

		// The environments stop while the waits for updates and the application stops below run, which can last until the host connections end.
		// Their graceful stops need the agent connections, so they have to finish before that.
		TCFuture<void> EnvironmentStops = fp_StopEnvironmentsAtShutdown(mp_Settings.m_KillHostsTimeoutOnShutdown - gc_ShutdownGuestForceStopMarginSeconds - ShutdownStopwatch.f_GetTime());

		auto CanDestroyFuture = mp_pCanDestroy->f_Future();
		mp_pCanDestroy.f_Clear();
		co_await fg_Move(CanDestroyFuture);

		co_await fp_CancelAllApplicationUpdatesOnStopAppManager();

		{
			TCFutureVector<uint32> ApplicationStops;
			for (auto &pApplication : mp_Applications)
				pApplication->f_Stop(EStopFlag_CloseEncryption) > ApplicationStops;

			co_await fg_AllDone(ApplicationStops).f_Wrap() > LogError.f_Warning("Failed to stop applications");
		}

		co_await fg_Move(EnvironmentStops).f_Wrap() > LogError.f_Warning("Failed to stop environments");

		for (auto &pApplication : mp_Applications)
		{
			pApplication->f_AbortPendingLaunches();
			pApplication->f_Clear();
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &Launch : mp_LaunchActors)
				fg_Move(Launch).f_Destroy() > Destroys;
			mp_LaunchActors.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy app launchers");
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &Subscription : mp_ChangeNotificationSubscriptions)
			{
				if (Subscription.m_fOnChange)
					fg_Move(Subscription.m_fOnChange).f_Destroy() > Destroys;
			}

			mp_ChangeNotificationSubscriptions.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy change notification subscriptions");
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &Subscription : mp_UpdateNotificationSubscriptions)
			{
				if (Subscription.m_fOnUpdate)
					fg_Move(Subscription.m_fOnUpdate).f_Destroy() > Destroys;

				// A callback that is still running holds the turn of the sequencer until it returns, which shutdown doesn't wait for.
				fg_Move(Subscription.m_Sequencer).f_Destroy() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to destroy update notification sequencer");
			}
			mp_UpdateNotificationSubscriptions.f_Clear();

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy update notification subscriptions");
		}

		{
			TCFutureVector<void> Destroys;

			for (auto &CloudManager : mp_CloudManagers)
			{
				if (CloudManager.m_AppManagerCloudManagerInterface)
					fg_Move(CloudManager.m_AppManagerCloudManagerInterface).f_Destroy() > Destroys;
				if (CloudManager.m_SensorReporterSubscription)
					fg_Exchange(CloudManager.m_SensorReporterSubscription, nullptr)->f_Destroy() > Destroys;
				if (CloudManager.m_LogReporterSubscription)
					fg_Exchange(CloudManager.m_LogReporterSubscription, nullptr)->f_Destroy() > Destroys;
				if (CloudManager.m_ExpectedOsVersionSubscription)
					fg_Exchange(CloudManager.m_ExpectedOsVersionSubscription, nullptr)->f_Destroy() > Destroys;
			}

			mp_CloudManagers.f_Clear();

			mp_SensorReporterInterface.f_Destroy() > Destroys;
			mp_LogReporterInterface.f_Destroy() > Destroys;

			co_await fg_AllDone(Destroys).f_Wrap() > LogError.f_Warning("Failed to destroy cloud managers or reporter interfaces");
		}

		{
			auto [AppManagerInterfaceDestroyResult, AppManagerCoordinationInterfaceDestroyResult] = co_await
				(
					mp_AppManagerInterface.f_Destroy() + mp_AppManagerCoordinationInterface.f_Destroy()
				)
				.f_Wrap()
			;
			if (!AppManagerInterfaceDestroyResult)
				AppManagerInterfaceDestroyResult > LogError.f_Warning("Failed to destroy app manager interface");
			if (!AppManagerCoordinationInterfaceDestroyResult)
				AppManagerCoordinationInterfaceDestroyResult > LogError.f_Warning("Failed to destroy app manager coordination interface");
		}

		if (mp_EnvironmentHostRegistration)
			co_await fg_Exchange(mp_EnvironmentHostRegistration, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy environment host registration");

		mp_EnvironmentHostActor = nullptr;

		{
			auto [EnvironmentInterfaceDestroyResult, EnvironmentHostInterfaceDestroyResult] = co_await (mp_EnvironmentInterface.f_Destroy() + mp_EnvironmentHostInterface.f_Destroy())
				.f_Wrap()
			;
			if (!EnvironmentInterfaceDestroyResult)
				EnvironmentInterfaceDestroyResult > LogError.f_Warning("Failed to destroy environment interface");
			if (!EnvironmentHostInterfaceDestroyResult)
				EnvironmentHostInterfaceDestroyResult > LogError.f_Warning("Failed to destroy environment host interface");
		}

		co_await mp_EnvironmentHostActors.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy environment host interface subscription");
		co_await mp_RemoteAppManagers.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy remote app managers interface subscription");
		co_await mp_AppInterfaceServer.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy app interface server");

		co_await mp_KeyManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy key manager interface subscription");
		co_await mp_VersionManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy version manager interface subscription");
		co_await mp_CloudManagerSubscription.f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy cloud manager interface subscription");

		if (mp_MainDirectoryMonitorSubscription)
			co_await fg_Exchange(mp_MainDirectoryMonitorSubscription, nullptr)->f_Destroy();

		if (mp_EnvironmentDataRootMonitorSubscription)
			co_await fg_Exchange(mp_EnvironmentDataRootMonitorSubscription, nullptr)->f_Destroy();

		if (mp_MainConfigFileMonitorSubscription)
			co_await fg_Exchange(mp_MainConfigFileMonitorSubscription, nullptr)->f_Destroy();

		if (mp_HostMonitor)
			co_await fg_Move(mp_HostMonitor).f_Destroy();

		if (mp_PatchingOSDependenciesSequence)
			co_await fg_Exchange(mp_PatchingOSDependenciesSequence, nullptr)->f_Destroy().f_Wrap() > LogError.f_Warning("Failed to end the patching turn of the package manager");

		co_await fg_Move(mp_OSDependenciesSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy OS dependencies sequencer");
		// A notification whose storing waits for the database holds the turn of the sequencer until the store ends, which shutdown doesn't wait
		// for.
		fg_Move(mp_UpdateNotificationSequencer).f_Destroy() > LogError.f_Warning("Failed to destroy update notification sequencer");
		co_await fg_Move(mp_EncryptionSensorReporterSequencer).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter sequencer");
		co_await fg_Move(mp_EncryptionSensorReporter.m_fReportReadings).f_Destroy().f_Wrap() > LogError.f_Warning("Failed to destroy encryption sensor reporter");

		co_return {};
	}
}

namespace NMib::NCloud
{
	TCActor<CDistributedAppActor> fg_ConstructApp_AppManager()
	{
		return fg_Construct<NAppManager::CAppManagerActor>();
	}
}
