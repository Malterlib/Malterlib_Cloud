// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Atomic/Atomic>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/RandomID>

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
#ifdef DPlatformFamily_macOS
		// Use the window client's reply to decide whether its VM could have started. Treat an absent reply as uncertain.
		bool fg_ReadWindowReply(TCAsyncResult<CEJsonSorted> &o_Result)
		{
			// A client that did not start a VM may have left an older instance running. Preserve that instance's registration.
			bool bStarted = true;
			CStr WindowError;
			if (o_Result && o_Result->f_IsObject())
			{
				if (auto *pStarted = o_Result->f_GetMember("Started", EJsonType_Boolean))
					bStarted = pStarted->f_Boolean();

				if (auto *pError = o_Result->f_GetMember("Error", EJsonType_String))
					WindowError = pError->f_String();
			}

			if (!WindowError.f_IsEmpty())
			{
				o_Result.f_Clear();
				o_Result.f_SetException(DMibErrorInstance(WindowError).f_ExceptionPointer());
			}

			return bStarted;
		}
#endif

		auto fg_InstallVMImage(CStr _Name, NVirtualization::CMacOSVMImageCreateParams _CreateParams, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<void>
		{
			using namespace NVirtualization;

			NStorage::TCSharedPointer<NAtomic::TCAtomic<fp64>> pProgress = fg_Construct(0.0);
			NStorage::TCSharedPointer<NAtomic::TCAtomic<bool>> pDone = fg_Construct(false);

			TCPromiseFuturePair<void> DonePromise;
			{
				auto Promise = DonePromise.m_Promise;
				fg_CreateMacOSVMImage
					(
						fg_Move(_CreateParams)
						, [pProgress](fp64 _Progress)
						{
							*pProgress = _Progress;
						}
					)
					> [Promise, pDone](TCAsyncResult<void> &&_Result) mutable
					{
						*pDone = true;
						if (!_Result)
							Promise.f_SetException(_Result.f_GetException());
						else
							Promise.f_SetResult();
					}
				;
			}

			// Let installation continue after disconnect. Stop reporting progress if the client cannot consume it.
			fp64 LastReportedProgress = -1.0;
			bool bReportProgress = true;
			while (!*pDone)
			{
				co_await fg_Timeout(2.0);

				fp64 Progress = *pProgress;
				if (bReportProgress && Progress > LastReportedProgress)
				{
					LastReportedProgress = Progress;
					auto OutputResult = co_await _pCommandLine->f_StdOut("Installing: {}%\n"_f << aint((Progress * 100.0).f_Get())).f_Wrap();
					if (!OutputResult)
					{
						DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Stopped reporting the install progress of VM image '{}': {}", _Name, OutputResult.f_GetExceptionStr());
						bReportProgress = false;
					}
				}
			}

			co_return co_await fg_Move(DonePromise.m_Future);
		}

		auto fg_StoreVMImageProvisioning(CStr _BundleDirectory, CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine) -> TCFuture<void>
		{
			CStr ProvisionUsername = _Params["ProvisionUsername"].f_AsString();
			CStr ProvisionPassword = _Params["ProvisionPassword"].f_AsString();
			if (ProvisionPassword.f_IsEmpty())
				ProvisionPassword = NCryptography::fg_RandomID(20);

			CEJsonSorted Provisioning;
			Provisioning["Username"] = ProvisionUsername;
			Provisioning["Password"] = ProvisionPassword;
			Provisioning["FullName"] = _Params["ProvisionFullName"].f_AsString();
			Provisioning["AutoLogin"] = _Params["ProvisionAutoLogin"].f_AsBoolean(true);
			Provisioning["EnableRemoteLogin"] = _Params["ProvisionEnableSSH"].f_AsBoolean(true);

			auto BlockingActorCheckout = fg_BlockingActor();

			CStr ProvisioningPath = fg_Format("{}/Provisioning.json", _BundleDirectory);
			CStr Contents = Provisioning.f_ToString();
			co_await
				(
					g_Dispatch(BlockingActorCheckout)
					/ [ProvisioningPath, Contents]()
					{
						// Restrict access to saved provisioning because it contains the guest administrator password.
						CFile::fs_WriteStringToFile(ProvisioningPath, Contents, true, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid);
					}
					% "Failed to write image provisioning"
				)
			;

			co_await _pCommandLine->f_StdOut
				(
					"Stored guest provisioning for user '{}' with password '{}'\n"
					"Booting with these provisioning settings requires a macOS 27 or later host and an AppManager build with the macOS 27 SDK or later.\n"
					"With --provision-enable-ssh enabled, an AppManager-hosted start can install the agent over SSH.\n"_f
					<< ProvisionUsername
					<< ProvisionPassword
				)
				.f_Wrap()
				> fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to report the stored guest provisioning of a VM image")
			;

			co_return {};
		}
	}

#ifdef DPlatformFamily_macOS
	TCFuture<uint32> CAppManagerActor::fp_CommandLine_VMSettings(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/VMSettings"}};

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Change VM settings in AppManager", Permissions, CallingHostInfo) % "Permission denied changing VM settings" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(VM settings, command)", Permissions["Command"]);

		bool bWindow = mp_pEnvironmentManager->m_bVMWindow;
		if (auto *pValue = _Params.f_GetMember("Window"))
		{
			bWindow = pValue->f_AsBoolean(false);

			if (mp_pEnvironmentManager->m_bChangingVMWindow)
				co_return Auditor.f_Exception("Another command is changing the VM settings");
		}

		if (bWindow == mp_pEnvironmentManager->m_bVMWindow)
		{
			co_await _pCommandLine->f_StdOut("Window: {}\n"_f << (mp_pEnvironmentManager->m_bVMWindow ? "true" : "false"));
			co_return 0;
		}

		mp_pEnvironmentManager->m_bChangingVMWindow = true;
		auto EndChange = g_OnScopeExit / [this]
			{
				mp_pEnvironmentManager->m_bChangingVMWindow = false;
			}
		;

		// Restart eligible VMs to apply the window setting because ownership cannot move between running processes. Leave command-line
		// window sessions with their clients.
		TCVector<TCSharedPointer<CEnvironment>> CheckedEnvironments;
		{
			TCVector<CStr> Names;
			for (auto &pEnvironment : mp_pEnvironmentManager->m_Environments)
			{
				if (!pEnvironment->m_Settings.f_Traits().m_bHasWindow || pEnvironment->m_bWindowOpen)
					continue;

				if (!pEnvironment->f_IsStarted() && !pEnvironment->m_bStarting)
					continue;

				CheckedEnvironments.f_Insert(fg_TempCopy(pEnvironment));
				Names.f_Insert(pEnvironment->m_Name);
			}

			co_await mp_pEnvironmentManager->f_CheckEnvironmentRestartAccess(fg_Move(Names), "Restart environments to apply VM settings in AppManager", CallingHostInfo);
		}

		// Take the setting into use after it is saved, so that repeating the command after a failed save does everything again
		mp_State.m_StateDatabase.m_Data["VMSettings"]["Window"] = bWindow;

		auto SaveResult = co_await mp_State.m_StateDatabase.f_Save().f_Wrap();
		if (!SaveResult)
		{
			mp_State.m_StateDatabase.m_Data["VMSettings"]["Window"] = mp_pEnvironmentManager->m_bVMWindow;

			// Another save can have stored the change meanwhile
			mp_State.m_StateDatabase.f_Save() > fg_LogWarning("Malterlib/Cloud/AppManager", "Failed to save the restored VM settings");

			co_return Auditor.f_Exception("Failed to save state: {}"_f << SaveResult.f_GetExceptionStr());
		}

		mp_pEnvironmentManager->m_bVMWindow = bWindow;
		Auditor.f_Info("Changed the VM window setting to {}"_f << bWindow);

		// Restart only what the access check covered. A virtual machine that started meanwhile gets the setting at its next start.
		TCVector<TCSharedPointer<CEnvironment>> RestartEnvironments;
		for (auto &pEnvironment : CheckedEnvironments)
		{
			if (!pEnvironment->m_bDeleted && !pEnvironment->m_bWindowOpen && (pEnvironment->f_IsStarted() || pEnvironment->m_bStarting))
				RestartEnvironments.f_Insert(fg_TempCopy(pEnvironment));
		}

		bool bConnected = co_await fp_CommandLineProgress(_pCommandLine, true, "Window: {}\n"_f << (mp_pEnvironmentManager->m_bVMWindow ? "true" : "false"), false);

		co_return co_await mp_pEnvironmentManager->f_RestartEnvironmentsForSettings(fg_Move(RestartEnvironments), _pCommandLine, bConnected);
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_EndEnvironmentWindowSession(TCSharedPointer<CEnvironment> _pEnvironment, bool _bWasStarted, bool _bWindowVMMayHaveRun)
	{
		_pEnvironment->m_bWindowOpen = false;

		// An uncertain window start can leave an agent registration to retire. Keep the existing registration if the client confirms
		// it did not start the VM.
		if (_bWindowVMMayHaveRun && !_pEnvironment->m_Actor && _pEnvironment->m_AgentInterface)
		{
			++_pEnvironment->m_AgentInterfaceAssignSequence;
			f_OnEnvironmentAgentDisconnected(_pEnvironment);
		}
		else if (_bWindowVMMayHaveRun && !_pEnvironment->m_Actor && !_pEnvironment->m_bStarting && !_pEnvironment->m_bStopping)
			fp_ClearStoppedEnvironmentApplications(_pEnvironment); // An earlier stop that failed can have kept them

		bool bRestart = _bWasStarted || _pEnvironment->m_bRestartAfterWindow;
		_pEnvironment->m_bRestartAfterWindow = false;

		if (!bRestart || _pEnvironment->m_bStoppedManually)
		{
			if (!_pEnvironment->f_IsStarted() && !_pEnvironment->m_bStarting)
				_pEnvironment->f_SetStatus(_pEnvironment->m_bStoppedManually ? "Stopped" : "Not started", CAppManagerInterface::EStatusSeverity_Warning);

			// Automatic updates can have been deferred, and an automatic start skipped, while the window was open
			if (!mp_pThis->mp_Shutdown.f_IsShuttingDown())
				mp_pThis->fp_UpdateApplicationDependencies();

			co_return {};
		}

		co_await f_EnsureEnvironmentStarted(_pEnvironment);
		mp_pThis->fp_UpdateApplicationDependencies();

		co_return {};
	}

	CStr CAppManagerActor::CEnvironmentManager::f_CheckOpenEnvironmentWindow(CEnvironment const &_Environment, CStr const &_BundleDirectory)
	{
		if (m_CreatingVMImageBundles.f_FindEqual(_BundleDirectory.f_LowerCase()))
			return "VM image bundle '{}' is being created"_f << _BundleDirectory;

		if (_Environment.m_bDeleted || _Environment.m_bRemoving || f_GetEnvironmentVMBundleDirectory(_Environment) != _BundleDirectory)
			return "Environment '{}' was removed or changed its VM image while the window opened"_f << _Environment.m_Name;

		if (_Environment.m_bWindowOpen)
			return "Environment '{}' is already open in a window"_f << _Environment.m_Name;

		// Without its parent application, the environment would use the image and storage directories of the AppManager
		CStr StorageError;
		CAppManagerInterface::EStatusSeverity StorageSeverity;
		if (!f_EnvironmentStorageReady(_Environment, StorageError, StorageSeverity))
			return "Cannot open environment '{}': {}"_f << _Environment.m_Name << StorageError;

		// Refuse a partially deleted environment before opening the window because the client would boot it directly.
		if (_Environment.m_bDataRemovalStarted)
			return "A removal of environment '{}' deleted part of its data. Remove it again with --delete-application-data."_f << _Environment.m_Name;

		return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_StopEnvironmentForWindow(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		fp64 GuestDeferralsEnd = CAppManagerGuestDeferral::fs_Now() + CAppManagerGuestDeferral::mc_LimitSeconds;
		TCSharedPointer<CFileApplyClosure> pFileApplyClosure = fg_Construct();
		pFileApplyClosure->m_Deadline = GuestDeferralsEnd;
		pFileApplyClosure->m_bAbortsStarts = true;

		// Release the stop closure before the window session accepts updates.
		auto UpdateAdmissionClosed = co_await fp_CloseUpdateAdmissionWhenIdle(_pEnvironment, GuestDeferralsEnd, false, pFileApplyClosure);

		co_await fp_StopEnvironmentInternal(_pEnvironment);

		co_return {};
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_EnvironmentWindow(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		using namespace NVirtualization;

		CStr Name = _Params["Name"].f_String();

		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/EnvironmentWindow"}};
		Permissions["Environment"] =
			{
				CPermissionQuery{"AppManager/EnvironmentAll", fg_Format("AppManager/Environment/{}", Name)}.f_Description("Access environment {} in AppManager"_f << Name)
			}
		;

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Open environment window in AppManager", Permissions, CallingHostInfo) % "Permission denied opening environment window" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(Environment window, command)", Permissions["Command"]);

		if (!HasPermissions["Environment"])
			co_return Auditor.f_AccessDenied("(Environment window, environment name)", Permissions["Environment"]);

		// The client opens the virtual machine by its path, which on another machine could name a different one
		CStr CallingHostID = CallingHostInfo.f_GetRealHostID();
		if (CallingHostID != mp_State.m_HostID && CallingHostID != mp_State.m_CommandLineHostID)
		{
			co_await _pCommandLine->f_StdErr("The window of an environment can only be opened on the machine of its AppManager\n");
			co_return 1;
		}

		if (!_pCommandLine->f_SupportsRequest())
		{
			co_await _pCommandLine->f_StdErr
				(
					"Use an AppManager client with --environment-window and request protocol 0x{nh} or later.\n"_f << uint32(ICCommandLineControl::EProtocolVersion_SupportRequest)
				)
			;
			co_return 1;
		}

		auto *pFindEnvironment = mp_pEnvironmentManager->m_Environments.f_FindEqual(Name);
		if (!pFindEnvironment)
		{
			co_await _pCommandLine->f_StdErr("No such environment '{}'\n"_f << Name);
			co_return 1;
		}

		auto pEnvironment = *pFindEnvironment;

		if (!pEnvironment->m_Settings.f_Traits().m_bHasWindow)
		{
			co_await _pCommandLine->f_StdErr("Environment '{}' is not a VM environment\n"_f << Name);
			co_return 1;
		}

		CStr BundleDirectory = mp_pEnvironmentManager->f_GetEnvironmentVMBundleDirectory(*pEnvironment);

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (!bBundleExists)
		{
			co_await _pCommandLine->f_StdErr("VM image bundle '{}' does not exist\n"_f << BundleDirectory);
			co_return 1;
		}

		if (CStr Error = mp_pEnvironmentManager->f_CheckOpenEnvironmentWindow(*pEnvironment, BundleDirectory); !Error.f_IsEmpty())
		{
			co_await _pCommandLine->f_StdErr("{}\n"_f << Error);
			co_return 1;
		}

		bool bWasStarted = pEnvironment->f_IsStarted() || pEnvironment->m_bStarting || pEnvironment->m_bStopping || pEnvironment->m_Actor;

		// Restore the environment after the window closes if it was active or a settings batch planned to restart it.
		bool bRestartOnClose = bWasStarted || pEnvironment->m_bSettingsRestartPending;

		// Reserve the image before the stop waits so another instance cannot boot from the bundle at the same time.
		pEnvironment->m_bWindowOpen = true;
		bool bWasStoppedManually = pEnvironment->m_bStoppedManually;
		bool bWindowRequested = false;

		// Release the bundle on exit. Try to restart a previously active environment unless it was manually stopped.
		auto EndWindowSession = co_await fg_AsyncDestroy
			(
				[this, pEnvironment, bRestartOnClose, &bWindowRequested]() -> TCFuture<void>
				{
					auto pLocalEnvironment = pEnvironment;
					bool bLocalWindowRequested = bWindowRequested;

					auto Result = co_await mp_pEnvironmentManager->f_EndEnvironmentWindowSession(pLocalEnvironment, bRestartOnClose, bLocalWindowRequested).f_Wrap();
					if (!Result)
					{
						DMibLogWithCategory
							(
								Malterlib/Cloud/AppManager
								, Error
								, "Failed to start environment '{}' after the window session: {}"
								, pLocalEnvironment->m_Name
								, Result.f_GetExceptionStr()
							)
						;
					}

					co_return {};
				}
			)
		;

		// Release the existing host's bundle lock before asking the client to start the VM.
		if (bWasStarted)
		{
			// If progress reporting fails before the stop, end the window session before changing the running VM.
			co_await _pCommandLine->f_StdOut("Stopping environment '{}'\n"_f << Name);

			auto StopResult = co_await mp_pEnvironmentManager->f_StopEnvironmentForWindow(pEnvironment).f_Wrap();
			if (!StopResult)
				co_return _pCommandLine->f_AddAsyncResult(StopResult);
		}

		// Keep the installed launch ID so the agent can register from the window session.
		co_await (mp_pEnvironmentManager->f_EnsureEnvironmentListen(pEnvironment) % "Failed to add environment listen");

		pEnvironment->f_SetStatus("Environment window open", CAppManagerInterface::EStatusSeverity_Warning);

		// Read the VM settings after stopping because they can change during the wait.
		CVirtualMachineConfig Config = fg_BuildEnvironmentVMConfig(mp_pEnvironmentManager->f_GetEnvironmentInstanceConfig(*pEnvironment));
		Config.m_Provisioning = co_await fg_LoadVMImageProvisioning(Config.m_BundleDirectory);
		co_await mp_pEnvironmentManager->f_CreateEnvironmentDataDisks(pEnvironment);

		CEJsonSorted WindowConfig = fg_BuildVMWindowConfig(Config, pEnvironment->m_Settings.m_VMBackend, fg_Format("AppManager Environment '{}'", Name));

		co_await _pCommandLine->f_StdOut
			(
				"Opening a window for environment '{}'\n"
				"Close the window to request guest shutdown. Close it again to force the VM to stop.\n"_f
				<< Name
			)
		;

		Auditor.f_Info("Opening a window for environment '{}'"_f << Name);

		// AppManager can't stop a VM that the client owns, so it must not start when the environments were already stopped
		if (mp_State.m_bStoppingApp || mp_Shutdown.f_RefusesLaunches())
			co_return Auditor.f_Exception("The AppManager is shutting down");

		if (pEnvironment->m_bStoppedManually && !bWasStoppedManually)
			co_return Auditor.f_Exception("Environment '{}' was stopped before its window opened"_f << Name);

		bWindowRequested = true;
		auto WindowResult = co_await _pCommandLine->f_Request(fg_Move(WindowConfig)).f_Wrap();

		bool bWindowVMMayHaveRun = fg_ReadWindowReply(WindowResult);
		if (!WindowResult)
			Auditor.f_Error("The window of environment '{}' failed: {}"_f << Name << WindowResult.f_GetExceptionStr());

		EndWindowSession.f_Clear();

		auto EndResult = co_await mp_pEnvironmentManager->f_EndEnvironmentWindowSession(pEnvironment, bRestartOnClose, bWindowVMMayHaveRun).f_Wrap();
		if (!EndResult)
		{
			if (WindowResult)
				co_return _pCommandLine->f_AddAsyncResult(EndResult);

			co_await _pCommandLine->f_StdErr("Failed to start environment '{}' after the window session: {}\n"_f << Name << EndResult.f_GetExceptionStr());
		}

		co_return _pCommandLine->f_AddAsyncResult(WindowResult);
	}
#endif

	// Return the directory that contains .VMImages for the parent application, or the AppManager root when no parent is set.
	CStr CAppManagerActor::fp_GetVMImageBaseDirectory(CStr const &_ParentApplication, CStr &o_Error)
	{
		if (_ParentApplication.f_IsEmpty())
			return mp_State.m_RootDirectory;

		auto *pFindApplication = mp_Applications.f_FindEqual(_ParentApplication);
		if (!pFindApplication)
		{
			o_Error = "Parent application '{}' does not exist"_f << _ParentApplication;
			return {};
		}

		if ((*pFindApplication)->f_IsChildApp() && !(*pFindApplication)->m_pParentApplication)
		{
			o_Error = "The parent of application '{}' does not exist"_f << _ParentApplication;
			return {};
		}

		if ((*pFindApplication)->f_NeedsEncryption() && !(*pFindApplication)->f_EncryptionOpened())
		{
			o_Error = "Parent application '{}' encryption is not yet opened"_f << _ParentApplication;
			return {};
		}

		if (CStr Application = mp_pEnvironmentManager->f_FindApplicationWithAccount(_ParentApplication); !Application.f_IsEmpty())
		{
			o_Error = "VM images cannot be stored in the directory of application '{}', which runs as its own user"_f << Application;
			return {};
		}

		// Use a host-side bundle directory. An application whose files live inside a guest cannot supply it.
		if (mp_pEnvironmentManager->f_ApplicationRemoteStorageEnvironment(**pFindApplication))
		{
			o_Error = "Parent application '{}' keeps its files in environment-managed storage"_f << _ParentApplication;
			return {};
		}

		return (*pFindApplication)->f_GetDirectory();
	}

	TCFuture<uint32> CAppManagerActor::fp_CommandLine_CreateVMImage(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		using namespace NVirtualization;

		CStr Name = _Params["Name"].f_String();
		CStr RestoreImage = CFile::fs_GetExpandedPath(CFile::fs_GetFullPath(_Params["RestoreImage"].f_String(), mp_State.m_RootDirectory));

		if (!CVersionManager::fs_IsValidApplicationName(Name))
		{
			co_await _pCommandLine->f_StdErr("'{}' is not a valid VM image name\n"_f << Name);
			co_return 1;
		}

		CStr ProvisionUsername = _Params["ProvisionUsername"].f_AsString();
		if (!ProvisionUsername.f_IsEmpty() && !fg_AppManager_IsValidVMProvisionUsername(ProvisionUsername))
		{
			co_await _pCommandLine->f_StdErr("'{}' is not a valid account name for the guest\n"_f << ProvisionUsername);
			co_return 1;
		}

		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto Auditor = f_Auditor({}, CallingHostInfo);

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["Command"] = {{"AppManager/CommandAll", "AppManager/Command/VMImageCreate"}};

		CStr ParentApplication = _Params["ParentApplication"].f_String();
		if (!ParentApplication.f_IsEmpty())
		{
			Permissions["ParentApplication"] =
				{
					CPermissionQuery{"AppManager/AppAll", "AppManager/App/{}"_f << ParentApplication}.f_Description("Access application {} in AppManager"_f << ParentApplication)
				}
			;
		}

		NContainer::TCMap<NStr::CStr, bool> HasPermissions = co_await
			(
				mp_Permissions.f_HasPermissions("Create VM image in AppManager", Permissions, CallingHostInfo) % "Permission denied creating VM image" % Auditor
			)
		;

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("(VM image create, command)", Permissions["Command"]);

		if (auto *pHasPermission = HasPermissions.f_FindEqual("ParentApplication"); pHasPermission && !*pHasPermission)
			co_return Auditor.f_AccessDenied("(VM image create, parent application)", Permissions["ParentApplication"]);

		if (!fg_IsVirtualizationBackendAvailable(EVirtualizationBackend_Default))
		{
			co_await _pCommandLine->f_StdErr("No virtualization backend is available on this host\n");
			co_return 1;
		}

		CStr ParentError;
		CStr BaseDirectory = fp_GetVMImageBaseDirectory(ParentApplication, ParentError);
		if (!ParentError.f_IsEmpty())
		{
			co_await _pCommandLine->f_StdErr("{}\n"_f << ParentError);
			co_return 1;
		}

		CStr BundleDirectory = fg_Format("{}/{}/{}", BaseDirectory, mcp_pVMImagesDirectory, Name);

		// Hold the bundle reservation until image creation and provisioning saves finish so the first boot sees the provisioning data.
		CStr BundleReservation = BundleDirectory.f_LowerCase();
		if (mp_pEnvironmentManager->m_CreatingVMImageBundles.f_FindEqual(BundleReservation))
		{
			co_await _pCommandLine->f_StdErr("The VM image '{}' is being created\n"_f << Name);
			co_return 1;
		}

		mp_pEnvironmentManager->m_CreatingVMImageBundles[BundleReservation];
		auto EndReservation = g_OnScopeExit / [this, BundleReservation]
			{
				mp_pEnvironmentManager->m_CreatingVMImageBundles.f_Remove(BundleReservation);
			}
		;

		co_await mp_pEnvironmentManager->f_CheckApplicationDirectoryOwners(ParentApplication);

		bool bBundleExists;
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			bBundleExists = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [BundleDirectory]()
					{
						return CFile::fs_FileExists(BundleDirectory, EFileAttrib_Directory);
					}
				)
			;
		}

		if (bBundleExists)
		{
			co_await _pCommandLine->f_StdErr("The VM image '{}' already exists\n"_f << Name);
			co_return 1;
		}

		CMacOSVMImageCreateParams CreateParams;
		CreateParams.m_BundleDirectory = BundleDirectory;
		CreateParams.m_RestoreImagePath = RestoreImage;
		CreateParams.m_CPUCount = (uint32)_Params["VMCPUCount"].f_AsInteger();
		CreateParams.m_MemoryMB = (uint64)_Params["VMMemoryMB"].f_AsInteger();
		CreateParams.m_DiskSizeGB = (uint64)_Params["DiskSizeGB"].f_AsInteger();

		co_await _pCommandLine->f_StdOut("Creating VM image '{}' and installing macOS from {}\n"_f << Name << RestoreImage);

		auto Result = co_await fg_InstallVMImage(Name, fg_Move(CreateParams), _pCommandLine).f_Wrap();

		if (Result && !ProvisionUsername.f_IsEmpty())
			co_await (fg_StoreVMImageProvisioning(BundleDirectory, _Params, _pCommandLine) % Auditor);

		if (Result)
			Auditor.f_Info("Created VM image '{}'"_f << Name);
		else
			Auditor.f_Error("Failed to create VM image '{}': {}"_f << Name << Result.f_GetExceptionStr());

		co_return _pCommandLine->f_AddAsyncResult(Result);
	}
}
