// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Cryptography/RandomID>
#include <Mib/File/FileBeneath>
#include "Malterlib_Cloud_App_AppManager.h"

#ifdef DPlatformFamily_Windows
#	include <Mib/Core/PlatformSpecific/WindowsFilePath>
#endif

namespace NMib::NCloud::NAppManager
{
	CStr CAppManagerActor::fp_GetApplicationStopErrors(TCAsyncResult<uint32> const &_Result, CStr const &_Name)
	{
		if (!_Result)
			return fg_Format("Error stopping application '{}'{\n}", _Result.f_GetExceptionStr());
		else if (*_Result)
			return fg_Format("Application '{}' exited with non 0 status: {}{\n}", _Name, *_Result);
		return {};
	}

	void CAppManagerActor::fsp_SetApplicationDirectoryAttributes(CStr const &_Directory)
	{
		CFile::fs_SetAttributes
			(
				_Directory
				, EFileAttrib_UnixAttributesValid
				| EFileAttrib_UserRead
				| EFileAttrib_UserWrite
				| EFileAttrib_UserExecute
				| EFileAttrib_GroupRead
				| EFileAttrib_GroupExecute
				| EFileAttrib_EveryoneRead
				| EFileAttrib_EveryoneExecute
			)
		;
	}

	void CAppManagerActor::fsp_UpdateAttributes(CStr const &_File)
	{
		auto CurrentAttributes = CFile::fs_GetAttributes(_File);
		CFile::fs_SetAttributes
			(
				_File
				, EFileAttrib_UnixAttributesValid
				| (CurrentAttributes & EFileAttrib_UserRead)
				| (CurrentAttributes & EFileAttrib_UserWrite)
				| (CurrentAttributes & EFileAttrib_UserExecute)
				| (CurrentAttributes & EFileAttrib_GroupRead)
				| (CurrentAttributes & EFileAttrib_GroupExecute)
				| (CurrentAttributes & EFileAttrib_EveryoneRead)
				| (CurrentAttributes & EFileAttrib_EveryoneExecute)
			)
		;
	}

	void CAppManagerActor::fsp_CreateApplicationUserGroup
		(
			CApplicationSettings const &_Settings
			, TCFunction<void (CStr const &_Info)> const &_fLogInfo
			, CStr const &_HomeDir
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
		)
	{
		CStr Group = _pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup);
		CStr User = _pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);

		if (!_Settings.m_RunAsGroup.f_IsEmpty())
		{
			CStr GroupID;
			if (!NSys::fg_UserManagement_GroupExists(Group, GroupID))
			{
				NSys::fg_UserManagement_CreateGroup(Group, GroupID);
				if (_fLogInfo)
					_fLogInfo(fg_Format("Created group '{}' with resulting group ID: {}", Group, GroupID));
			}
		}
		if (!_Settings.m_RunAsUser.f_IsEmpty())
		{
			CStr UserID;
			if (!NSys::fg_UserManagement_UserExists(User, UserID))
			{
				NSys::fg_UserManagement_CreateUser
					(
						Group
						, User
#ifdef DPlatformFamily_Windows
						, _Settings.m_RunAsUserPassword
#else
						, ""
#endif
						, User
						, _HomeDir
						, UserID
						, _Settings.m_bRunAsUserHasShell ? NSys::EUserManagementCreateUserFlag_ShellAccess : NSys::EUserManagementCreateUserFlag_None
					)
				;
				if (_fLogInfo)
					_fLogInfo(fg_Format("Created user '{}' with resulting user ID: {}", User, UserID));
			}
		}
	}

	auto CAppManagerActor::fsp_UpdateApplicationFilePermissions
		(
			CStr const &_ApplicationDir
			, TCSharedPointer<CApplication> const &_pApplication
			, CApplicationSettings const &_Settings
			, CVersionManager::CVersionInformation const &_FilesVersionInfo
			, TCVector<CStr> const &_Files
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
			, TCFunction<void (CStr const &_Info)> const &_fLogInfo
			, EApplicationSetting _ReassignFileOwners
			, NAtomic::TCAtomic<bool> const *_pAbort
		)
		-> TCMap<CStr, CStr>
	{
		TCMap<CStr, CStr> LowPortExecutablesToGrant;

		// Stop before creating another entry when the abort flag is set. Shutdown can unmount the parent's encrypted storage, so its path
		// can then refer to the unencrypted mount point.
		if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
			DMibError("The update of the application file permissions was aborted");

		CStr LinkDirectory = _Settings.m_ParentApplication.f_IsEmpty() ? _ApplicationDir : CFile::fs_GetPath(_ApplicationDir);

		// Home and temporary directories can point to storage managed by an administrator. Preserve those links and leave ownership of
		// their targets to the administrator. The parent account can also control a linked child directory.
		bool bLinkedChild = LinkDirectory != _ApplicationDir && CFile::fs_FileExists(_ApplicationDir, EFileAttrib_Link);
		TCSet<CStr> Directories;
		for (auto pDirectory : {".home", ".tmp"})
		{
			if (CFile::fs_FileExists(_ApplicationDir / pDirectory, EFileAttrib_Link))
				continue;

			if (bLinkedChild)
				CFile::fs_CreateDirectory(_ApplicationDir / pDirectory);
			else
				fg_AppManager_CreateApplicationDirectory(_ApplicationDir, pDirectory);

			Directories[pDirectory];
		}

		CStr User = _pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);
		CStr Group = _pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup);
		CStr ReassignUser = (_ReassignFileOwners & EApplicationSetting_RunAsUser) != EApplicationSetting_None ? User : CStr();
		CStr ReassignGroup = (_ReassignFileOwners & EApplicationSetting_RunAsGroup) != EApplicationSetting_None ? Group : CStr();
		bool bReassign = !ReassignUser.f_IsEmpty() || !ReassignGroup.f_IsEmpty();

		TCSet<CStr> ReassignedEntries;
		for (auto &File : _Files)
		{
			if (User.f_IsEmpty() && Group.f_IsEmpty())
				break;

			if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
				DMibError("The update of the application file permissions was aborted");

			// Assign the requested account to newly unpacked directories and retained package entries when ownership is being reassigned.
			// Real parent directories can need ownership changes even when the package does not list them.
			if (CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_Link))
				Directories[CFile::fs_GetPath(File)];
			else if (CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_File))
			{
				Directories[CFile::fs_GetPath(File)];
				if (bReassign && !fg_AppManager_HasLinkedParent(_ApplicationDir, File) && fg_AppManager_ApplicationFileNeedsOwners(_ApplicationDir / File, ReassignUser, ReassignGroup))
					ReassignedEntries[File];
			}
			else if (bReassign && CFile::fs_FileExists(_ApplicationDir / File, EFileAttrib_Directory))
				ReassignedEntries[File];
		}

		fg_AppManager_SetApplicationDirectoryOwners(LinkDirectory, _ApplicationDir, Directories, User, Group, _pAbort);
		if (!ReassignedEntries.f_IsEmpty())
			fg_AppManager_SetApplicationDirectoryOwners(LinkDirectory, _ApplicationDir, ReassignedEntries, ReassignUser, ReassignGroup, _pAbort);

#ifdef DPlatformFamily_Linux
		// Changing an executable's owner clears its capabilities. Grant cap_net_bind_service to eligible executables in the installed version's list.
		// A restart between reassignment and the grant can leave the capability unset.
		if (auto pLowPortExetutables = _FilesVersionInfo.m_ExtraInfo.f_GetMember("LowPortExecutables", EJsonType_Array))
		{
			for (auto &Executable : pLowPortExetutables->f_Array())
			{
				if (_pAbort && _pAbort->f_Load(NAtomic::gc_MemoryOrder_Relaxed))
					DMibError("The update of the application file permissions was aborted");

				if (!Executable.f_IsString())
					continue;

				CStr ExecutablePath = _ApplicationDir / Executable.f_String();
				try
				{
					ExecutablePath = fg_AppManager_LowPortExecutablePath(_ApplicationDir, Executable.f_String());
					if (ExecutablePath.f_IsEmpty())
						continue;

					CProcessLaunch::fs_LaunchTool("setcap", {"cap_net_bind_service=ep", ExecutablePath});
					_fLogInfo("Setup low port executable support: setcap cap_net_bind_service=ep {}"_f << ExecutablePath);
				}
				catch (CException const &_Exception)
				{
					_fLogInfo("Failed to setup low port executable support running 'setcap cap_net_bind_service=ep {}': {}"_f << ExecutablePath << _Exception);

					// Save a digest for retries after dependency installation. Check the file type before opening the executable by path.
					try
					{
						if (CFileBeneath::fs_GetType(_ApplicationDir, Executable.f_String()) == EFileBeneathType::mc_File)
							LowPortExecutablesToGrant[Executable.f_String()] = fg_AppManager_LowPortExecutableDigest(ExecutablePath);
					}
					catch (CException const &_Exception)
					{
						_fLogInfo("Could not read low-port executable '{}'. The next launch will skip granting capabilities to it. {}"_f << ExecutablePath << _Exception);
					}
				}
			}
		}
#endif

		fsp_SetApplicationDirectoryAttributes(_ApplicationDir);

		return LowPortExecutablesToGrant;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StopApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Stop, ApplicationName);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_StartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Start, ApplicationName);

		co_return 0;
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_RestartApplication(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr ApplicationName = _Params["Name"].f_String();
		fp_ReportInProgress(_pCommandLine, ApplicationName);

		co_await mp_AppManagerInterface.m_Actor(&CAppManagerInterfaceImplementation::f_Restart, ApplicationName);

		co_return 0;
	}

	// A start or restart request should remain eligible for automatic launch if its dependencies are still unavailable.
	void CAppManagerActor::fp_LaunchWhenDependenciesSatisfied(TCSharedPointer<CApplication> const &_pApplication)
	{
		if (_pApplication->m_bStopped && !_pApplication->m_bDeleted && !_pApplication->f_IsLaunched())
			_pApplication->m_bAutoStart = true;
	}

	TCFuture<void> CAppManagerActor::fp_ClearPreventLaunch(TCSharedPointer<CApplication> _pApplication)
	{
		if (!_pApplication->m_bPreventLaunch_User && !_pApplication->m_bPreventLaunch_Update && !_pApplication->m_bPreventLaunch_DelayAfterFailure)
			co_return {};

		_pApplication->m_bPreventLaunch_User = false;
		_pApplication->m_bPreventLaunch_Update = false;
		_pApplication->m_bPreventLaunch_DelayAfterFailure = false;

		co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save application state");
		co_return {};
	}

	// Refuse a start once shutdown begins. If shutdown starts while saving cleared launch blocks, restore them. Return the original blocks
	// so the caller can also restore them if shutdown interrupts the subsequent launch.
	TCFuture<CAppManagerActor::CPreventLaunchFlags> CAppManagerActor::fp_ClearPreventLaunchUnlessStopping(TCSharedPointer<CApplication> _pApplication)
	{
		if (mp_State.m_bStoppingApp)
			co_return DMibErrorInstance("The AppManager is shutting down");

		CPreventLaunchFlags Previous;
		Previous.m_bUser = _pApplication->m_bPreventLaunch_User;
		Previous.m_bUpdate = _pApplication->m_bPreventLaunch_Update;
		Previous.m_bDelayAfterFailure = _pApplication->m_bPreventLaunch_DelayAfterFailure;

		co_await fp_ClearPreventLaunch(_pApplication);

		if (!mp_State.m_bStoppingApp)
			co_return fg_Move(Previous);

		co_await fp_RestorePreventLaunch(_pApplication, Previous);

		co_return DMibErrorInstance("The AppManager is shutting down");
	}

	TCFuture<void> CAppManagerActor::fp_RestorePreventLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous)
	{
		if (!_Previous.m_bUser && !_Previous.m_bUpdate && !_Previous.m_bDelayAfterFailure)
			co_return {};

		_pApplication->m_bPreventLaunch_User = _pApplication->m_bPreventLaunch_User || _Previous.m_bUser;
		_pApplication->m_bPreventLaunch_Update = _pApplication->m_bPreventLaunch_Update || _Previous.m_bUpdate;
		_pApplication->m_bPreventLaunch_DelayAfterFailure = _pApplication->m_bPreventLaunch_DelayAfterFailure || _Previous.m_bDelayAfterFailure;

		co_await (fp_UpdateApplicationJson(_pApplication) % "Failed to save application state");
		co_return {};
	}

	// Restore the previous launch blocks when shutdown interrupts an explicit start or restart. Log a failed save without replacing the
	// launch result.
	auto CAppManagerActor::fp_RestorePreventLaunchAfterShutdownEndedLaunch(TCSharedPointer<CApplication> _pApplication, CPreventLaunchFlags _Previous, CDistributedAppAuditor _Auditor)
		-> TCFuture<void>
	{
		if (!mp_State.m_bStoppingApp)
			co_return {};

		auto Result = co_await fp_RestorePreventLaunch(_pApplication, _Previous).f_Wrap();
		if (!Result)
			_Auditor.f_Warning(fg_Format("Failed to restore the launch blocks of '{}': {}", _pApplication->m_Name, Result.f_GetExceptionStr()));

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Start(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationStart"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Start application", Permissions) % "Permission denied starting application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application start, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application start, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		// An automatic stop can run outside the application operation guard. The agent can return a launch result before the process has
		// finished stopping.
		CActorSubscription InProgressScope;
		while (true)
		{
			while (pApplication->m_bPendingStop && !pApplication->m_bDeleted)
			{
				auto StopResult = co_await pApplication->m_OnStops.f_Insert().f_Future().f_Wrap();
				if (!StopResult)
					Auditor.f_Warning(fg_Format("The stop that the start of '{}' waited for failed: {}", _Name, StopResult.f_GetExceptionStr()));
			}

			if (pApplication->m_bDeleted)
				co_return Auditor.f_Exception("Application has been deleted, aborting");

			InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
			if (!pApplication->m_bPendingStop)
				break;

			co_await fg_Exchange(InProgressScope, nullptr)->f_Destroy();
		}
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		if (!pApplication->m_ProcessLaunch.f_IsOfType<void>() || pApplication->m_bLaunched)
			co_return Auditor.f_Exception("Application already started");

		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		auto LaunchAppResult = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!LaunchAppResult)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			pThis->fp_LaunchWhenDependenciesSatisfied(pApplication);
			co_return Auditor.f_Exception(fg_Format("Failed to launch app. Might retry periodically. {}", LaunchAppResult.f_GetExceptionStr()));
		}

		if (LaunchAppResult->m_StartupError)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			co_return Auditor.f_Exception(fg_Format("Application startup failed: {}", LaunchAppResult->m_StartupError));
		}

		Auditor.f_Info(fg_Format("Started '{}'", _Name));

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Stop(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationStop"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Stop application", Permissions) % "Permission denied stopping application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application stop, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application stop, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		// A waiting launch counts as started. The stop blocks relaunch in memory before joining a pending automatic stop.
		if (pApplication->m_bStopped && !pApplication->m_bStopIncomplete && (pApplication->m_bPreventLaunch_User || (!pApplication->m_bAutoStart && !pApplication->m_bPendingStop)))
			co_return Auditor.f_Exception("Application already stopped");

		// A process can survive a failed stop and report its exit later. Only override the status here when the application was waiting to
		// launch or still stopping.
		bool bWaitedToLaunch = pApplication->m_bStopped && (!pApplication->m_bStopIncomplete || pApplication->m_bPendingStop);

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_PreventLaunchUser).f_Wrap();

		NStr::CStr Error = pThis->fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
			Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application");

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		if (bWaitedToLaunch)
			pThis->fp_AppLaunchStateChanged(pApplication, "Stopped", CAppManagerInterface::EStatusSeverity_Warning);

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}

	NConcurrency::TCFuture<void> CAppManagerActor::CAppManagerInterfaceImplementation::f_Restart(NStr::CStr _Name)
	{
		auto pThis = m_pThis;
		auto Auditor = pThis->f_Auditor();

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/ApplicationRestart"}};
		Permissions["App"] = {CPermissionQuery{"AppManager/AppAll", fg_Format("AppManager/App/{}", _Name)}.f_Description("Access application {} in AppManager"_f << _Name)};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				pThis->mp_Permissions.f_HasPermissions("Restart application", Permissions) % "Permission denied restarting application" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Application restart, command)", Permissions["Command"]);

		if (!HasPermissions["App"])
			co_return Auditor.f_AccessDenied("(Application restart, app name)", Permissions["App"]);

		auto pOldApplication = pThis->mp_Applications.f_FindEqual(_Name);
		if (!pOldApplication)
			co_return Auditor.f_Exception(fg_Format("No such application '{}'", _Name));

		TCSharedPointer<CApplication> pApplication = *pOldApplication;

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		// Refuse a restart before stopping the application if shutdown is already in progress. Recheck after the stop.
		if (pThis->mp_State.m_bStoppingApp)
			co_return Auditor.f_Exception("The AppManager is shutting down");

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_None).f_Wrap();

		NStr::CStr Error = pThis->fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
			Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application");

		if (pApplication->m_bDeleted || pApplication->m_bForceRemoving)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		TCAsyncResult<CAppLaunchResult> Result = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!Result)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			pThis->fp_LaunchWhenDependenciesSatisfied(pApplication);
			co_return Auditor.f_Exception(fg_Format("Failed to launch app. Might retry periodically. {}", Result.f_GetExceptionStr()));
		}

		if (Result->m_StartupError)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
			co_return Auditor.f_Exception(fg_Format("Application startup failed: {}", Result->m_StartupError));
		}

		Auditor.f_Info(fg_Format("Restarted '{}'", _Name));

		co_await fg_Move(DestroyInProgress);
		co_await pThis->fp_SyncNotifications(_Name);

		co_return {};
	}
}

#ifdef DPlatformFamily_Linux
namespace NMib::NCloud
{
	NStr::CStr fg_AppManager_LowPortExecutableDigest(NStr::CStr const &_Path)
	{
		return NFile::CFile::fs_GetFileChecksum_SHA256(_Path).f_GetString();
	}

	// The digest check applies at lookup time. The grant later uses the returned path.
	NStr::CStr fg_AppManager_InstalledLowPortExecutablePath(NStr::CStr const &_Directory, NStr::CStr const &_Executable, NStr::CStr const &_InstalledDigest)
	{
		NStr::CStr Path = fg_AppManager_LowPortExecutablePath(_Directory, _Executable);
		if (Path.f_IsEmpty())
			return {};

		// Skip paths that resolve to special files at lookup because the digest read can block.
		if (NFile::CFileBeneath::fs_GetType(_Directory, _Executable) != NFile::EFileBeneathType::mc_File)
			return {};

		if (fg_AppManager_LowPortExecutableDigest(Path) != _InstalledDigest)
		{
			DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Skipping low-port capabilities for '{}' because the executable changed after installation", Path);
			return {};
		}

		return Path;
	}
}
#endif
