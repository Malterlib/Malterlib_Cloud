// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager.h"

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>

namespace NMib::NCloud::NAppManager
{
	auto CAppManagerActor::CAppManagerInterfaceImplementation::f_ChangeSettings(NStr::CStr _Name, CApplicationChangeSettings _ChangeSettings, CApplicationSettings _Settings)
		-> NConcurrency::TCFuture<void>
	{
		CAppManagerActor::CApplicationSettings ApplicationSettings;
		EApplicationSetting ChangedSettings = EApplicationSetting_None;
		ApplicationSettings.f_FromInterfaceSettings(_Settings, ChangedSettings);

		CChangeSettingsParams Params;
		Params.m_Name = fg_Move(_Name);
		Params.m_Settings = fg_Move(ApplicationSettings);
		Params.m_ChangedSettings = ChangedSettings;
		Params.m_bUpdateFromVersionInfo = _ChangeSettings.m_bUpdateFromVersionInfo;
		Params.m_bForce = _ChangeSettings.m_bForce;
		Params.m_CallingHostInfo = fg_GetCallingHostInfo();
		Params.m_fOnInfo = [](CStr const &_Info)
			{
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Change Settings: {}", _Info);
			}
		;

		co_return co_await m_pThis->fp_ChangeApplicationSettings(fg_Move(Params));
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_ChangeApplicationSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Name = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, Name);

		CApplicationSettings Settings;
		EApplicationSetting ChangedSettings = EApplicationSetting_None;

		bool bUpdateFromVersionInfo = _Params["UpdateFromVersionInfo"].f_Boolean();
		bool bForce = _Params["Force"].f_Boolean();

		{
			CStr Error;
			if (!Settings.f_ParseSettings(_Params, ChangedSettings, Error, false))
				co_return DMibErrorInstance(Error);
		}

		CChangeSettingsParams Params;
		Params.m_Name = Name;
		Params.m_Settings = fg_Move(Settings);
		Params.m_ChangedSettings = ChangedSettings;
		Params.m_bUpdateFromVersionInfo = bUpdateFromVersionInfo;
		Params.m_bForce = bForce;
		Params.m_CallingHostInfo = fg_GetCallingHostInfo();
		Params.m_fOnInfo = [=](CStr const &_Info)
			{
				*_pCommandLine += _Info + DMibNewLine;
				DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "{}", _Info);
			}
		;

		auto Result = co_await fp_ChangeApplicationSettings(fg_Move(Params)).f_Wrap();

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}

	TCFuture<void> CAppManagerActor::fp_UpdateAppManagerApplicationVersion(TCSharedPointer<CApplication> _pApplication, uint32 _OldVersion)
	{
		auto fOnInfo = [Name = _pApplication->m_Name](CStr const &_Info)
			{
				DMibLogCategory(Name);
				DMibLog(Info, "App manager version upgrade: {}", _Info);
			}
		;

		fOnInfo("Upgrading from {nfh} to {nfh}"_f << _OldVersion << mcp_CurrentAppMangerVersion);

		auto BlockingActorCheckout = fg_BlockingActor();

		auto LowPortExecutablesToGrant = co_await
			(
				g_Dispatch(BlockingActorCheckout) /
				[
					=
					, Directory = _pApplication->f_GetDirectory()
					, pUniqueUserGroup = mp_pUniqueUserGroup
					, VersionInfo = _pApplication->m_LastInstalledVersionInfo
					, pAbort = mp_pAbortFileReplacements
				]
				() mutable -> TCOptional<TCMap<CStr, CStr>>
				{
					if (_OldVersion < 0x101)
					{
						// Naming of user names changed

						fsp_CreateApplicationUserGroup(_pApplication->m_Settings, fOnInfo, Directory / ".home", pUniqueUserGroup);

						CStr NewOwner = pUniqueUserGroup->f_GetUser(_pApplication->m_Settings.m_RunAsUser);
						CStr NewGroup = pUniqueUserGroup->f_GetGroup(_pApplication->m_Settings.m_RunAsGroup);

						CStr OldOwner = CFile::fs_GetOwner(Directory);
						CStr OldGroup = CFile::fs_GetGroup(Directory);

						bool bChangedOwner = !NewOwner.f_IsEmpty() && NewOwner != OldOwner;
						bool bChangedGroup = !NewGroup.f_IsEmpty() && NewGroup != OldGroup;

						if (bChangedOwner || bChangedGroup)
						{
							for (auto &File : CFile::fs_FindFiles(Directory / "*", EFileAttrib_File | EFileAttrib_Directory, true, false))
							{
								if (pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
									DMibError("The upgrade of the application was aborted");

								if (bChangedOwner)
								{
									CStr CurrentOwner = CFile::fs_GetOwner(File);
									if (CurrentOwner == OldOwner)
										CFile::fs_SetOwner(File, NewOwner);
								}

								if (bChangedGroup)
								{
									CStr CurrentGroup = CFile::fs_GetGroup(File);
									if (CurrentGroup == OldGroup)
										CFile::fs_SetGroup(File, NewGroup);
								}
							}
						}

						return fsp_UpdateApplicationFilePermissions
							(
								Directory
								, _pApplication
								, _pApplication->m_Settings
								, VersionInfo
								, _pApplication->m_Files
								, pUniqueUserGroup
								, fOnInfo
								, EApplicationSetting_None
								, pAbort.f_Get()
							)
						;
					}

					return {};
				}
			)
		;

		if (LowPortExecutablesToGrant)
			_pApplication->m_LowPortExecutablesToGrant = fg_Move(*LowPortExecutablesToGrant);

		if (_OldVersion < 0x101)
		{
			if (_pApplication->m_LastTriedInstalledVersionInfo.m_ExtraInfo.f_GetMemberValue("DistributedApp", false).f_Boolean())
				_pApplication->m_Settings.m_bDistributedApp = true;
		}

		fOnInfo("Upgrading from {nfh} to {nfh} finished"_f << _OldVersion << mcp_CurrentAppMangerVersion);

		co_return {};
	}

	auto CAppManagerActor::fp_ChangeApplicationSettings(CChangeSettingsParams _Params) -> TCFuture<void>
	{
		TCSharedPointer<CChangeSettingsState> pState = fg_Construct();
		auto &State = *pState;
		State.m_Params = fg_Move(_Params);
		State.m_Auditor = f_Auditor({}, State.m_Params.m_CallingHostInfo);
		auto &Auditor = State.m_Auditor;

		co_await fp_ChangeSettings_CheckPermissions(pState);

		auto *pFindApplication = mp_Applications.f_FindEqual(State.m_Params.m_Name);
		if (!pFindApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", State.m_Params.m_Name));

		auto pApplication = *pFindApplication;
		State.m_pApplication = pApplication;

		auto &Application = *pApplication;

		auto InProgressScope = co_await (fp_SetInProgressWithWait(pApplication, "ChangeApplicationSettings") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		if (Application.m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		co_await fp_ChangeSettings_FindChanges(pState);

		if (Application.m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		if ((State.m_ChangedSettings & EApplicationSetting_LaunchEnvironment) && !State.m_NewSettings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(State.m_NewSettings.m_LaunchEnvironment); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);

			co_await mp_pEnvironmentManager->f_CheckEnvironmentAccess(State.m_NewSettings.m_LaunchEnvironment, State.m_Params.m_CallingHostInfo);
		}

		if (State.m_ChangedSettings & (EApplicationSetting_RunAsUser | EApplicationSetting_ParentApplication | EApplicationSetting_SelfUpdateSource))
		{
			if (CStr Error = mp_pEnvironmentManager->f_CheckEnvironmentApplicationAccount(Application.m_Name, State.m_NewSettings); !Error.f_IsEmpty())
				co_return Auditor.f_Exception(Error);
		}

		if (CStr Error = fp_ChangeSettings_CheckStorage(State); !Error.f_IsEmpty())
			co_return Auditor.f_Exception(Error);

#ifdef DPlatformFamily_Windows
		if (!State.m_NewSettings.m_RunAsUser.f_IsEmpty() && ((State.m_ChangedSettings & EApplicationSetting_RunAsUser) || State.m_NewSettings.m_RunAsUserPassword.f_IsEmpty()))
		{
			State.m_NewSettings.m_RunAsUserPassword = fg_HighEntropyRandomID("23456789ABCDEFGHJKLMNPQRSTWXYZabcdefghijkmnopqrstuvwxyz&=*!@~^") + "2Dg&";
			State.m_ChangedSettings |= EApplicationSetting_RunAsUserPassword;
		}

		// A settings change can set an account password independently of an update. Forget the cached update password before attempting the
		// change.
		if (!State.m_NewSettings.m_RunAsUser.f_IsEmpty() && (State.m_ChangedSettings & EApplicationSetting_RunAsUserPassword))
			mp_GeneratedRunAsPasswords.f_Remove(State.m_NewSettings.m_RunAsUser);
#endif

		if (State.m_ChangedSettings & EApplicationSetting_EncryptionStorage)
			co_return Auditor.f_Exception("Changing encryption storage is not supported");
		if (State.m_ChangedSettings & EApplicationSetting_EncryptionFileSystem)
			co_return Auditor.f_Exception("Changing encryption file system is not supported");
		if (State.m_ChangedSettings & EApplicationSetting_ParentApplication)
			co_return Auditor.f_Exception("Changing parent application is not supported");
		if (State.m_ChangedSettings == EApplicationSetting_None && !State.m_Params.m_bForce)
		{
			State.m_Params.m_fOnInfo("No settings were changed. To update file permissions run with --force");
			co_return {};
		}

		if (!(State.m_ChangedSettings & EApplicationSetting_NeedUpdateSettings) && !State.m_Params.m_bForce)
		{
			co_await fp_ChangeSettings_ApplyWithoutRestart(pState);

			co_return {};
		}

		co_await fp_ChangeSettings_StopAndApply(pState);

		if (Application.m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		pApplication->m_bPreventLaunch_DelayAfterFailure = false;

		CStr DependenciesMessage;
		CAppManagerInterface::EStatusSeverity Severity;
		bool bNeedsEncryption = false;
		if (!pApplication->f_DependenciesSatisfied(DependenciesMessage, Severity, bNeedsEncryption))
		{
			State.m_Params.m_fOnInfo(fg_Format("Application settings were successfully changed. Launch skipped because of missing dependencies: {}", DependenciesMessage));
			Auditor.f_Info("Updated application settings");

			fp_SetAppLaunchStatus(pApplication, DependenciesMessage, Severity);

			// A stop for a settings change permits automatic launch when dependencies recover. Preserve existing user and update launch
			// blocks.
			if (!pApplication->m_bPreventLaunch_User && !pApplication->m_bPreventLaunch_Update)
				pApplication->m_bAutoStart = true;

			co_return {};
		}

		State.m_Params.m_fOnInfo("Launching applicaion with changed settings");

		CAppLaunchResult LaunchResult = co_await (fp_LaunchApp(pApplication, false) % "Failed to launch app. Will retry periodically." % Auditor);

		State.m_Params.m_fOnInfo("Application settings were successfully changed");
		if (LaunchResult.m_StartupError)
			State.m_Params.m_fOnInfo("Application startup failed: {}"_f << LaunchResult.m_StartupError);

		Auditor.f_Info("Updated application settings");

		co_await fg_Move(DestroyInProgress);
		co_await fp_SyncNotifications(State.m_Params.m_Name);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_ChangeSettings_CheckPermissions(TCSharedPointer<CChangeSettingsState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationChangeSettings"}};
		Permissions["App"] =
			{
				CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", State.m_Params.m_Name)}.f_Description("Access application {} in AppManager"_f << State.m_Params.m_Name)
			}
		;
		if (!State.m_Params.m_Settings.m_VersionManagerApplication.f_IsEmpty() && (State.m_Params.m_ChangedSettings & EApplicationSetting_VersionManagerApplication))
		{
			CStr const &App = State.m_Params.m_Settings.m_VersionManagerApplication;
			Permissions["Version"] = {CPermissionQuery{"AppManager/VersionAppAll", "AppManager/VersionApp/{}"_f << App}.f_Description("Access application {} in AppManager"_f << App)};
		}

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Change applications settings in AppManager", Permissions, State.m_Params.m_CallingHostInfo)
				% "Permission denied changing application settings"
				% Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application change settings, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application change settings, app name)", Permissions["App"]);

		if (auto *pVersion = HasPermissions.f_FindEqual("Version"))
		{
			if (!*pVersion)
				co_return Auditor.f_AccessDenied("(Application change settings, version application)", Permissions["Version"]);
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_ChangeSettings_FindChanges(TCSharedPointer<CChangeSettingsState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto &Application = *State.m_pApplication;

		CApplicationSettings Settings;
		State.m_ChangedSettings = EApplicationSetting_None;

		if (State.m_Params.m_bUpdateFromVersionInfo)
		{
			if (!Application.m_LastInstalledVersion.f_IsValid())
				co_return Auditor.f_Exception("Found no install from last version to get settings from");
			{
				auto CaptureScope = co_await (g_CaptureExceptions % "Failed to get settings from version info" % Auditor);
				Settings.f_FromVersionInfo(Application.m_LastInstalledVersionInfo, State.m_ChangedSettings);
			}
		}

		Settings.f_ApplySettings(State.m_Params.m_ChangedSettings, State.m_Params.m_Settings);
		State.m_ChangedSettings |= State.m_Params.m_ChangedSettings;

		State.m_NewSettings = Application.m_Settings;
		State.m_NewSettings.f_ApplySettings(State.m_ChangedSettings, Settings);

		{
			CStr Error;
			if (!State.m_NewSettings.f_Validate(Error))
				co_return Auditor.f_Exception(Error);
		}

		State.m_ChangedSettings = Application.m_Settings.f_ChangedSettings(State.m_NewSettings);

		co_return {};
	}

	// Keep installed files in their storage. A settings change can reuse host storage or the same guest, but cannot move files to another
	// environment or to the host.
	CStr CAppManagerActor::fp_ChangeSettings_CheckStorage(CChangeSettingsState const &_State)
	{
		auto &Application = *_State.m_pApplication;

		if (_State.m_ChangedSettings & EApplicationSetting_LaunchEnvironment)
		{
			auto pOldStorage = mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(Application);
			auto pNewStorage = mp_pEnvironmentManager->f_LaunchEnvironmentRemoteStorage(_State.m_NewSettings.m_LaunchEnvironment);
			if (pOldStorage != pNewStorage)
			{
				if (pOldStorage)
				{
					return fg_Format
						(
							"Application '{}' keeps its files in the storage of environment '{}', so it cannot move out of it. Remove the application and add it "
							"again with the new launch environment instead."
							, Application.m_Name
							, pOldStorage->m_Name
						)
					;
				}

				return fg_Format
					(
						"Environment '{}' keeps application files in storage it manages, so application '{}' cannot move into it from host storage. Remove the "
						"application and add it again with the new launch environment instead."
						, _State.m_NewSettings.m_LaunchEnvironment
						, Application.m_Name
					)
				;
			}
		}

		if (_State.m_ChangedSettings & (EApplicationSetting_LaunchEnvironment | EApplicationSetting_ParentApplication))
			return mp_pEnvironmentManager->f_CheckParentApplicationStorage(_State.m_NewSettings);

		return {};
	}

	TCFuture<void> CAppManagerActor::fp_ChangeSettings_ApplyWithoutRestart(TCSharedPointer<CChangeSettingsState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;
		auto &Application = *pApplication;

		Application.m_Settings = State.m_NewSettings;
		if (State.m_ChangedSettings & (EApplicationSetting_VersionManagerApplication | EApplicationSetting_UpdateGroup | EApplicationSetting_AutoUpdate))
			fp_OnAppUpdateInfoChange(pApplication);

		fp_SendAppChange_AddedOrChanged(Application);

		State.m_Params.m_fOnInfo("Saving application state");
		co_await (fp_UpdateApplicationJson(pApplication) % "Failed to save application state" % Auditor);

		if (Application.m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		if (State.m_ChangedSettings & EApplicationSetting_BackupEnabled)
		{
			if (Application.m_Settings.m_bBackupEnabled)
			{
				// Without its parent, the application is stopped, and the next launch starts the backup
				if (!Application.f_IsRemoving())
					fp_ApplicationStartBackup(pApplication);
			}
			else if (Application.m_BackupClient)
				co_await (fg_Move(Application.m_BackupClient).f_Destroy() % "Failed to stop backup client" % Auditor);
		}

		State.m_Params.m_fOnInfo("Application settings were successfully changed");
		Auditor.f_Info("Updated application settings (No restart required)");

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_ChangeSettings_StopAndApply(TCSharedPointer<CChangeSettingsState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		// A new application with the name of the removed parent has other storage
		TCSharedPointer<CApplication> pInitialParent;
		if (pApplication->m_pParentApplication)
			pInitialParent = fg_Explicit(pApplication->m_pParentApplication);

		auto OnResume = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (pApplication->f_IsRemoving())
						return Auditor.f_Exception("Application has been deleted, aborting");

					auto *pParent = pApplication->m_pParentApplication;
					if (pInitialParent && pParent && pParent != pInitialParent.f_Get() && pParent->m_Name == pInitialParent->m_Name)
						return Auditor.f_Exception("The parent application was replaced, aborting");

					return {};
				}
			)
		;

		co_await (fp_ChangeEncryption(pApplication, EEncryptOperation_Open, false) % "Failed to open encryption" % Auditor);

		State.m_Params.m_fOnInfo("Stopping old application");

		bool bWasActive = !pApplication->m_bStopped || pApplication->m_bAutoStart;

		// A change that is refused leaves the application as it was, also when the parent is removed during the stop
		auto LaunchAgain = g_OnScopeExit / [&]
			{
				if (bWasActive)
					fp_LaunchWhenDependenciesSatisfied(pApplication);
			}
		;

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_None).f_Wrap();

		CStr Error = fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
		{
			State.m_Params.m_fOnInfo(Error);
			Auditor.f_Warning(Error);
		}

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application, aborting update");

		// Recheck the destination after stopping the application because it can be removed before the new settings hold a reference to it.
		if (!State.m_NewSettings.m_LaunchEnvironment.f_IsEmpty())
		{
			if (CStr EnvironmentError = mp_pEnvironmentManager->f_CheckEnvironmentAcceptsApplications(State.m_NewSettings.m_LaunchEnvironment); !EnvironmentError.f_IsEmpty())
				co_return Auditor.f_Exception(EnvironmentError);
		}

		// Recheck the account restrictions of environments because an environment can adopt the application as its storage or agent source
		// while the stop waits.
		if (State.m_ChangedSettings & (EApplicationSetting_RunAsUser | EApplicationSetting_ParentApplication | EApplicationSetting_SelfUpdateSource))
		{
			if (CStr AccountError = mp_pEnvironmentManager->f_CheckEnvironmentApplicationAccount(pApplication->m_Name, State.m_NewSettings); !AccountError.f_IsEmpty())
				co_return Auditor.f_Exception(AccountError);
		}

		if (CStr StorageError = fp_ChangeSettings_CheckStorage(State); !StorageError.f_IsEmpty())
			co_return Auditor.f_Exception(StorageError);

		bool bCountedTowardHostLimits = fp_ApplicationCountsTowardHostLimits(*pApplication);

		LaunchAgain.f_Clear();
		pApplication->m_Settings = State.m_NewSettings;
		if (State.m_ChangedSettings & (EApplicationSetting_VersionManagerApplication | EApplicationSetting_UpdateGroup | EApplicationSetting_AutoUpdate))
			fp_OnAppUpdateInfoChange(pApplication);

		if ((State.m_ChangedSettings & EApplicationSetting_LaunchEnvironment) && fp_ApplicationCountsTowardHostLimits(*pApplication) != bCountedTowardHostLimits)
			fp_UpdateLimits();

		fp_SendAppChange_AddedOrChanged(*pApplication);

		co_await fp_ChangeSettings_SaveAndUpdateFiles(_pState);

		co_return {};
	}

	TCFuture<void> CAppManagerActor::fp_ChangeSettings_SaveAndUpdateFiles(TCSharedPointer<CChangeSettingsState> _pState)
	{
		auto &State = *_pState;
		auto &Auditor = State.m_Auditor;
		auto pApplication = State.m_pApplication;

		State.m_Params.m_fOnInfo("Saving application state and update application files");

		auto BlockingActorCheckout = fg_BlockingActor();

		auto [Result, UpdateJsonResults] = co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) /
					[
						pApplication
						, NewSettings = State.m_NewSettings
						, ChangedSettings = State.m_ChangedSettings
						, bForce = State.m_Params.m_bForce
						, fOnInfo = State.m_Params.m_fOnInfo
						, Directory = pApplication->f_GetDirectory()
						, pUniqueUserGroup = mp_pUniqueUserGroup
						, bRemoteStorage = (bool)mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(*pApplication)
						, VersionInfo = pApplication->m_LastInstalledVersionInfo
						, pAbort = mp_pAbortFileReplacements
					]
					() -> TCOptional<TCMap<CStr, CStr>>
					{
						// Let the agent apply account and ownership changes at the next launch. Saved settings can get ahead of guest
						// ownership if startup is interrupted.
						if (bRemoteStorage)
							return {};

						fsp_CreateApplicationUserGroup(NewSettings, fOnInfo, Directory / ".home", pUniqueUserGroup);
						return fsp_UpdateApplicationFilePermissions
							(
								Directory
								, pApplication
								, NewSettings
								, VersionInfo
								, pApplication->m_Files
								, pUniqueUserGroup
								, fOnInfo
								, bForce ? EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup : ChangedSettings & (EApplicationSetting_RunAsUser | EApplicationSetting_RunAsGroup)
								, pAbort.f_Get()
							)
						;
					}
				)
				+ fp_UpdateApplicationJson(pApplication)
			)
			.f_Wrap()
		;

		if (pApplication->m_bDeleted)
			co_return {};

		if (!Result && !UpdateJsonResults)
			co_return Auditor.f_Exception("Failed to update application files and save application state: {} {}"_f << Result.f_GetExceptionStr() << UpdateJsonResults.f_GetExceptionStr());
		else if (!Result)
			co_return Auditor.f_Exception("Failed to update application files: {}"_f << Result.f_GetExceptionStr());
		else if (!UpdateJsonResults)
			co_return Auditor.f_Exception("Failed to save application state: {}"_f << UpdateJsonResults.f_GetExceptionStr());
		else
			State.m_Params.m_fOnInfo("Application state successfully stored, so any changes will persist");

		// Persist the pending capability list after the ownership pass because changing ownership can clear a grant.
		if (*Result && pApplication->m_LowPortExecutablesToGrant != **Result)
		{
			pApplication->m_LowPortExecutablesToGrant = fg_Move(**Result);
			co_await (fp_UpdateApplicationJson(pApplication) % "Failed to save application state" % Auditor);
		}

		co_return {};
	}
}
