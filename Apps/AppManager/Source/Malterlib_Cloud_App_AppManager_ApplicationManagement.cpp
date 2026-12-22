// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Encoding/JsonShortcuts>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Cryptography/RandomID>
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

	static constexpr EFileAttrib gc_RootAttributes
		= EFileAttrib_UnixAttributesValid
		| EFileAttrib_UserRead
		| EFileAttrib_UserWrite
		| EFileAttrib_UserExecute
		| EFileAttrib_GroupRead
		| EFileAttrib_GroupExecute
		| EFileAttrib_EveryoneRead
		| EFileAttrib_EveryoneExecute
	;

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

	auto CAppManagerActor::fsp_UnpackApplication
		(
			CStr const &_ApplicationRootDirectory
			, CStr const &_Source
			, CStr const &_Destination
			, CStr const &_ApplicationName
			, CApplicationSettings const &_Settings
			, TCVector<CStr> &o_Files
			, TCSet<CStr> const &_AllowExist
			, bool _bForceInstall
			, TCSharedPointer<CUniqueUserGroup> const &_pUniqueUserGroup
		)
		-> CStr
	{
		CStr Return;
		if (!_bForceInstall && CFile::fs_FileExists(_Destination))
		{
			auto FoundFiles = CFile::fs_FindFiles(_Destination + "/*");
			for (auto &File : FoundFiles)
			{
				if (!_AllowExist.f_FindEqual(File))
					DMibError(fg_Format("Application already exists at: '{}'. You have to manually delete it to resue the name", _Destination));
			}
		}
		if (CFile::fs_FileExists(_Source, EFileAttrib_Directory))
		{
			CFile::fs_DiffCopyFileOrDirectory
				(
					_Source
					, _Destination
					, [&](CFile::EDiffCopyChange _Change, NStr::CStr const &_Source, NStr::CStr const &_Destination, NStr::CStr const &_Link) -> CFile::EDiffCopyChangeAction
					{
						if
						(
							_bForceInstall
							&& (_Change == CFile::EDiffCopyChange_DirectoryDeleted || _Change == CFile::EDiffCopyChange_FileDeleted || _Change == CFile::EDiffCopyChange_LinkDeleted)
						)
						{
							return CFile::EDiffCopyChangeAction_Skip;
						}

						for (auto &Allow : _AllowExist)
						{
							if (_Destination.f_StartsWith(Allow))
								return CFile::EDiffCopyChangeAction_Skip;
						}
						return CFile::EDiffCopyChangeAction_Perform;
					}
					, {}
					, 0.0
				)
			;
		}
		else
		{
			CFile::fs_CreateDirectory(_Destination);
			TCVector<CStr> Options;

			CStr Output = fsp_RunTool
				(
					CStr::CFormat("[{}] Extracting application") << _ApplicationName
					, _ApplicationRootDirectory / "bin/bsdtar"
					, _Destination
					, fg_CreateVector<CStr>("--no-same-owner", "--no-xattr", "-xf", _Source)
				)
			;
			Return = Output;
		}

		auto &Settings = _Settings;

		if (!Settings.m_Executable.f_IsEmpty())
		{
			CStr ExcutableFile = fg_Format("{}/{}", _Destination, Settings.m_Executable);
			if
			(
				!CFile::fs_FileExists
				(
					ExcutableFile
#ifdef DPlatformFamily_Windows
					, EFileAttrib_File
#else
					, EFileAttrib_Executable
#endif
				)
			)
			{
				DMibError(fg_Format("Executable file '{}' does not exist or does not have the executable flag set", ExcutableFile));
			}
		}

		CFile::CFindFilesOptions FindOptions(_Destination + "/*", true);
		FindOptions.m_AttribMask = EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link | EFileAttrib_FindDirectoryLast;

		auto Files = CFile::fs_FindFiles(FindOptions);

		CFile::fs_SetAttributes(_Destination, gc_RootAttributes);

		umint PrefixLen = _Destination.f_GetLen() + 1;
		for (auto &File : Files)
		{
			bool bFound = false;
			for (auto &Allow : _AllowExist)
			{
				if (File.m_Path.f_StartsWith(Allow))
				{
					bFound = true;
					break;
				}
			}
			if (bFound)
				continue;

			if (!Settings.m_RunAsUser.f_IsEmpty())
				CFile::fs_SetOwner(File.m_Path, _pUniqueUserGroup->f_GetUser(Settings.m_RunAsUser));
			if (!Settings.m_RunAsGroup.f_IsEmpty())
				CFile::fs_SetGroup(File.m_Path, _pUniqueUserGroup->f_GetGroup(Settings.m_RunAsGroup));

			fsp_UpdateAttributes(File.m_Path);

			o_Files.f_Insert(File.m_Path.f_Extract(PrefixLen));
		}

		return Return;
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

	// _FilesVersionInfo is the version info of the files in _ApplicationDir, which names the low port executables.
	// _ReassignFileOwners selects with EApplicationSetting_RunAsUser and EApplicationSetting_RunAsGroup the parts of the account of _Settings
	// that the regular files and the package directories of _Files get, for entries that an install or update brings, a changed account or a
	// forced update of the permissions; otherwise those entries keep the owners an administrator can have given them. Setting *_pAbort ends the
	// pass over the files with an error.
	void CAppManagerActor::fsp_UpdateApplicationFilePermissions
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
	{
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
				}
			}
		}
#endif

		CFile::fs_SetAttributes(_ApplicationDir, gc_RootAttributes);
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

		auto InProgressScope = co_await (pThis->fp_SetInProgressWithWait(pApplication, "Start") % Auditor);
		auto DestroyInProgress = co_await fg_AsyncDestroy(fg_Move(InProgressScope));

		if (!pApplication->m_ProcessLaunch.f_IsOfType<void>())
			co_return Auditor.f_Exception("Application already started");

		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		auto LaunchAppResult = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!LaunchAppResult)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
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

		if (pApplication->m_bStopped)
			co_return Auditor.f_Exception("Application already stopped");

		TCAsyncResult<uint32> ExitStatus = co_await pApplication->f_Stop(EStopFlag_PreventLaunchUser).f_Wrap();

		NStr::CStr Error = pThis->fp_GetApplicationStopErrors(ExitStatus, pApplication->m_Name);

		if (!Error.f_IsEmpty())
			Auditor.f_Warning(Error);

		if (!ExitStatus)
			co_return Auditor.f_Exception("Failed to exit old application");

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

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

		if (pApplication->m_bDeleted)
			co_return Auditor.f_Exception("Application has been deleted, aborting");

		CPreventLaunchFlags PreviousPreventLaunch = co_await (pThis->fp_ClearPreventLaunchUnlessStopping(pApplication) % Auditor);

		TCAsyncResult<CAppLaunchResult> Result = co_await pThis->fp_LaunchApp(pApplication, true).f_Wrap();

		if (!Result)
		{
			co_await pThis->fp_RestorePreventLaunchAfterShutdownEndedLaunch(pApplication, PreviousPreventLaunch, Auditor);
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
