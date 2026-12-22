// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		CStr fg_NormalizePath(CStr const &_Path)
		{
			CStr Path = _Path;
			while (Path.f_StartsWith("//"))
				Path = Path.f_Extract(1);

			return CFile::fs_GetExpandedPath(Path, false).f_TrimRight("/");
		}
	}

	// Include environment storage under child application directories when checking the parent application's storage.
	CStr CAppManagerActor::CEnvironmentManager::f_FindEnvironmentStoringDataInApplication(CStr const &_Application)
	{
		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_Settings.m_ParentApplication == _Application)
				return pEnvironment->m_Name;

			auto *pParent = mp_pThis->mp_Applications.f_FindEqual(pEnvironment->m_Settings.m_ParentApplication);
			if (pParent && (*pParent)->m_Settings.m_ParentApplication == _Application)
				return pEnvironment->m_Name;
		}

		return {};
	}

	// AppManager works in the storage of an environment with its own privileges. Refuse an application account that could rename that storage or
	// replace the files of the agent, including through a parent directory.
	CStr CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentApplicationAccount(CStr const &_Application, CApplicationSettings const &_NewSettings)
	{
		if (_NewSettings.m_RunAsUser.f_IsEmpty() && f_FindApplicationWithAccount(_NewSettings.m_ParentApplication).f_IsEmpty())
			return {};

		// The application can be one that is added again after its directory remained
		CStr Directory = mp_pThis->mp_State.m_RootDirectory / "App";
		if (!_NewSettings.m_ParentApplication.f_IsEmpty())
			Directory = Directory / _NewSettings.m_ParentApplication;
		Directory = Directory / _Application;

		auto fInDirectoryTree = [&](CStr const &_UsedApplication)
			{
				if (_UsedApplication == _Application)
					return true;

				auto pUsedApplication = fp_FindInstalledOrAddingApplication(_UsedApplication);
				return pUsedApplication && fsp_IsInDirectory(pUsedApplication->f_GetDirectory(), Directory);
			}
		;

		for (auto &pEnvironment : m_Environments)
		{
			auto &Settings = pEnvironment->m_Settings;
			if (fInDirectoryTree(Settings.m_ParentApplication) || fInDirectoryTree(Settings.m_AgentApplication))
				return fg_Format("Environment '{}' uses the directory of the application, which therefore cannot run as its own user", pEnvironment->m_Name);
		}

		return {};
	}

	// Keep the storage and the agent files of environments outside directories assigned to configured application accounts.
	CStr CAppManagerActor::CEnvironmentManager::fp_CheckEnvironmentAccounts(CEnvironmentSettings const &_Settings)
	{
		if (CStr Application = f_FindApplicationWithAccount(_Settings.m_ParentApplication); !Application.f_IsEmpty())
		{
			return "Environments cannot store their data in the directory of application '{}', which runs as its own user, since that account could redirect files AppManager uses"_f
				<< Application
			;
		}

		if (CStr Application = f_FindApplicationWithAccount(_Settings.m_AgentApplication); !Application.f_IsEmpty())
			return "Environments cannot run their agent from the directory of application '{}', which runs as its own user, since that account could replace the agent"_f << Application;

		return {};
	}

	TCSharedPointer<CAppManagerActor::CApplication> CAppManagerActor::CEnvironmentManager::fp_FindInstalledOrAddingApplication(CStr const &_Application)
	{
		for (auto *pApplications : {&mp_pThis->mp_Applications, &mp_pThis->mp_AddingApplications})
		{
			if (auto *pApplication = pApplications->f_FindEqual(_Application))
				return *pApplication;
		}

		return {};
	}

	// The file systems of macOS and Windows usually ignore case
	bool CAppManagerActor::CEnvironmentManager::fsp_IsInDirectory(CStr const &_Path, CStr const &_Directory)
	{
		CStr Path = fg_NormalizePath(_Path) + "/";
		CStr Directory = fg_NormalizePath(_Directory) + "/";
#ifdef DPlatformFamily_Linux
		return Path.f_StartsWith(Directory);
#else
		return Path.f_LowerCase().f_StartsWith(Directory.f_LowerCase());
#endif
	}

	// Returns an application with an account of its own whose directory is or contains the directory of _Application, which that account can then change.
	// Applications that are being added, and updates that bring an account, count before their settings are in place.
	CStr CAppManagerActor::CEnvironmentManager::f_FindApplicationWithAccount(CStr const &_Application)
	{
		auto pUsedApplication = fp_FindInstalledOrAddingApplication(_Application);
		if (!pUsedApplication)
			return {};

		auto fHasAccount = [&](TCSharedPointer<CApplication> const &_pOther)
			{
				if (!_pOther->m_Settings.m_RunAsUser.f_IsEmpty())
					return true;

				for (auto &pUpdateWeak : mp_pThis->mp_RunningUpdates)
				{
					auto pUpdate = pUpdateWeak.f_Lock();
					if (pUpdate && pUpdate->m_pApplication == _pOther && pUpdate->m_pNewSettings && !pUpdate->m_pNewSettings->m_RunAsUser.f_IsEmpty())
						return true;
				}

				return false;
			}
		;

		CStr Directory = pUsedApplication->f_GetDirectory();
		for (auto *pApplications : {&mp_pThis->mp_Applications, &mp_pThis->mp_AddingApplications})
		{
			for (auto &pOther : *pApplications)
			{
				if (fHasAccount(pOther) && fsp_IsInDirectory(Directory, pOther->f_GetDirectory()))
					return pOther->m_Name;
			}
		}

		return {};
	}

	// An application without an account can still have a directory that belongs to the account it had before
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_CheckApplicationDirectoryOwners(CStr _Application)
	{
#ifndef DPlatformFamily_Windows
		TCVector<CStr> Directories;
		if (auto *pApplication = mp_pThis->mp_Applications.f_FindEqual(_Application))
		{
			CStr Directory = (*pApplication)->f_GetDirectory();
			Directories.f_Insert(Directory);

			// The directory of the parent remains when the parent is removed
			if ((*pApplication)->f_IsChildApp())
				Directories.f_Insert(CFile::fs_GetPath(Directory));
		}

		auto BlockingActorCheckout = fg_BlockingActor();
		co_await
			(
				g_Dispatch(BlockingActorCheckout) / [Directories = fg_Move(Directories)]
				{
					CStr User = NSys::fg_UserManagement_GetProcessEffectiveUserName();
					for (auto &Directory : Directories)
					{
						if (!CFile::fs_FileExists(Directory, EFileAttrib_Directory))
							continue;

						CStr Owner = CFile::fs_GetOwner(Directory); // An application account gets the target of a linked directory
						if (Owner != User && Owner != "root")
						{
							DMibError
								(
									"Environments cannot use the directory '{}', which belongs to '{}', since that account could redirect files AppManager uses. Change its owner to '{}'."_f
									<< Directory
									<< Owner
									<< User
								)
							;
						}
					}
				}
			)
		;
#endif

		co_return {};
	}

	bool CAppManagerActor::CEnvironmentManager::f_EnvironmentStorageReady(CEnvironment const &_Environment, CStr &o_Error, CAppManagerInterface::EStatusSeverity &o_Severity)
	{
		if (_Environment.m_Settings.m_ParentApplication.f_IsEmpty())
			return true;

		auto pParentApplication = f_GetEnvironmentParentApplication(_Environment);
		if (!pParentApplication)
		{
			o_Error = fg_Format("Parent application '{}' does not exist", _Environment.m_Settings.m_ParentApplication);
			o_Severity = CAppManagerInterface::EStatusSeverity_Error;
			return false;
		}

		if (pParentApplication->f_IsChildApp() && !pParentApplication->m_pParentApplication)
		{
			o_Error = fg_Format("The parent of application '{}' does not exist", _Environment.m_Settings.m_ParentApplication);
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
}
