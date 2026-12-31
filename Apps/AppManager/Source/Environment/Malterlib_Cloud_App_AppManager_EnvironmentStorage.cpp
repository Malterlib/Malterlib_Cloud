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

	// After the removal of an application with encrypted storage, nothing keeps a container from starting with the empty mount point and writing there
	CStr CAppManagerActor::CEnvironmentManager::f_FindEnvironmentMountingEncryptedStorage(CApplication const &_Application)
	{
		if (_Application.m_Settings.m_EncryptionStorage.f_IsEmpty())
			return {};

		CStr Directory = _Application.f_GetDirectory();
		for (auto &pEnvironment : m_Environments)
		{
			auto &Settings = pEnvironment->m_Settings;
			if (!Settings.f_Traits().m_bReportsMounts)
				continue;

			for (auto &Mount : Settings.m_ContainerExtraMounts)
			{
				if (fg_AppManager_PathsOverlap(Settings.m_ContainerExtraMounts.fs_GetKey(Mount), Directory))
					return pEnvironment->m_Name;
			}
		}

		return {};
	}

	// AppManager works in the storage of an environment with its own privileges. Refuse an application account that could rename that storage or
	// replace the files of the agent, including through a parent directory.
	CStr CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentApplicationAccount(CStr const &_Application, CApplicationSettings const &_NewSettings)
	{
		if (_NewSettings.m_RunAsUser.f_IsEmpty() && f_FindApplicationWithAccount(_NewSettings.m_ParentApplication).f_IsEmpty())
			return {};

		// The application can be one that is added again after its directory remained. The files of an application in a guest are not in that directory.
		bool bOnHost = !f_LaunchEnvironmentRemoteStorage(_NewSettings.m_LaunchEnvironment);
		CStr Directory = mp_pThis->mp_State.m_RootDirectory / "App";
		if (!_NewSettings.m_ParentApplication.f_IsEmpty())
			Directory = Directory / _NewSettings.m_ParentApplication;
		Directory = Directory / _Application;

		auto fInDirectoryTree = [&](CStr const &_UsedApplication)
			{
				if (_UsedApplication == _Application)
					return true;

				auto pUsedApplication = fp_FindInstalledOrAddingApplication(_UsedApplication);
				return bOnHost && pUsedApplication && fsp_IsInDirectory(pUsedApplication->f_GetDirectory(), Directory);
			}
		;

		CStr BundlePrefix = Directory.f_LowerCase() + "/";
		for (auto &Bundle : m_CreatingVMImageBundles)
		{
			if (bOnHost && Bundle.f_StartsWith(BundlePrefix))
				return "A VM image is being created in the directory of the application, which therefore cannot run as its own user";
		}

		for (auto &pEnvironment : m_Environments)
		{
			auto &Settings = pEnvironment->m_Settings;
			bool bUsed = fInDirectoryTree(Settings.m_ParentApplication);
			for (auto &AgentApplication : fp_AgentApplicationNames(Settings.m_AgentApplication))
				bUsed = bUsed || fInDirectoryTree(AgentApplication);

			// The new settings can make the application the source that the alias finds
			if (_NewSettings.m_bSelfUpdateSource && Settings.m_AgentApplication == CStr("SelfUpdate.{}"_f << DMalterlibCloudPlatform))
			{
				auto pAgentApplication = fp_FindAgentApplication(Settings.m_AgentApplication);
				bUsed = bUsed || !pAgentApplication || pAgentApplication->m_Settings.m_bSelfUpdateSource;
			}

			if (bUsed)
				return fg_Format("Environment '{}' uses the directory of the application, which therefore cannot run as its own user", pEnvironment->m_Name);
		}

		return {};
	}

	// The applications that an agent name selects now, or can select once the applications that are being added are installed
	TCVector<CStr> CAppManagerActor::CEnvironmentManager::fp_AgentApplicationNames(CStr const &_AgentApplication)
	{
		if (_AgentApplication.f_IsEmpty())
			return {};

		TCVector<CStr> Names = {_AgentApplication};
		auto pAgentApplication = fp_FindAgentApplication(_AgentApplication);
		if (pAgentApplication)
			Names.f_Insert(pAgentApplication->m_Name);

		// An installed distribution goes before a self-update source
		bool bCanSelectSource = !pAgentApplication || pAgentApplication->m_Settings.m_bSelfUpdateSource;
		if (bCanSelectSource && _AgentApplication == CStr("SelfUpdate.{}"_f << DMalterlibCloudPlatform))
		{
			for (auto &pAdding : mp_pThis->mp_AddingApplications)
			{
				if (pAdding->m_Settings.m_bSelfUpdateSource)
					Names.f_Insert(pAdding->m_Name);
			}
		}

		return Names;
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

		// Check the parent of the aliased self-update source because its run-as account can own the source directory.
		for (auto &AgentApplication : fp_AgentApplicationNames(_Settings.m_AgentApplication))
		{
			if (CStr Application = f_FindApplicationWithAccount(AgentApplication); !Application.f_IsEmpty())
				return "Environments cannot run their agent from the directory of application '{}', which runs as its own user, since that account could replace the agent"_f << Application;
		}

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
				if (fHasAccount(pOther) && fsp_IsInDirectory(Directory, pOther->f_GetDirectory()) && (pOther == pUsedApplication || !f_ApplicationRemoteStorageEnvironment(*pOther)))
					return pOther->m_Name;
			}
		}

		return {};
	}

	// An application without an account can still have a directory that belongs to the account it had before
	TCFuture<void> CAppManagerActor::CEnvironmentManager::f_CheckApplicationDirectoryOwners(CStr _Application)
	{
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
					for (auto &Directory : Directories)
					{
						if (!CFile::fs_FileExists(Directory, EFileAttrib_Directory))
							continue;

						CStr Owner = fg_AppManager_UntrustedDirectoryOwner(Directory);
						if (Owner.f_IsEmpty())
							continue;

#ifdef DPlatformFamily_Windows
						// The name of Administrators depends on the language of Windows. A former owner can keep access that was granted to it.
						CStr Correction = "Change its owner to 'S-1-5-32-544' and remove all access of '{}' to it."_f << Owner;
#else
						CStr Correction = "Change its owner to '{}'."_f << NSys::fg_UserManagement_GetProcessEffectiveUserName();
#endif
						DMibError
							(
								"Environments cannot use the directory '{}', which belongs to '{}', since that account could redirect files AppManager uses. {}"_f
								<< Directory
								<< Owner
								<< Correction
							)
						;
					}
				}
			)
		;

		co_return {};
	}

	bool CAppManagerActor::CEnvironmentManager::fp_EnvironmentUsesRemoteStorage(CEnvironment const &_Environment)
	{
		return _Environment.m_Settings.f_Traits().m_bRunsInGuest;
	}

	// Each VM image bundle includes a writable boot disk. Reserve it for one environment.
	CStr CAppManagerActor::CEnvironmentManager::fp_FindEnvironmentSharingVMImage(CStr const &_Name, CEnvironmentSettings const &_Settings)
	{
		if (!_Settings.f_Traits().m_bHasMachineBundle)
			return {};

		for (auto &pEnvironment : m_Environments)
		{
			if (pEnvironment->m_Name == _Name || !pEnvironment->m_Settings.f_Traits().m_bHasMachineBundle)
				continue;

			// Compare image names without case within the configured parent because those names become bundle paths.
			if (pEnvironment->m_Settings.m_VMImage.f_CmpNoCase(_Settings.m_VMImage) == 0 && pEnvironment->m_Settings.m_ParentApplication == _Settings.m_ParentApplication)
				return pEnvironment->m_Name;
		}

		return {};
	}

	// Compare guest application names without case because different spellings can resolve to the same storage directory.
	CStr CAppManagerActor::CEnvironmentManager::f_FindApplicationSharingEnvironmentStorage(CStr const &_Name, CApplicationSettings const &_Settings)
	{
		auto pEnvironment = f_LaunchEnvironmentRemoteStorage(_Settings.m_LaunchEnvironment);
		if (!pEnvironment)
			return {};

		for (auto *pApplications : {&mp_pThis->mp_Applications, &mp_pThis->mp_AddingApplicationsInStorage})
		{
			for (auto &pApplication : *pApplications)
			{
				if (pApplication->m_Name != _Name && pApplication->m_Name.f_CmpNoCase(_Name) == 0 && f_ApplicationRemoteStorageEnvironment(*pApplication) == pEnvironment)
					return pApplication->m_Name;
			}
		}

		return {};
	}

	CStr CAppManagerActor::CEnvironmentManager::f_CheckApplicationEncryptionStorage(CApplication const &_Application)
	{
		auto pEnvironment = f_ApplicationRemoteStorageEnvironment(_Application);
		if (!pEnvironment || _Application.m_Settings.m_EncryptionStorage.f_IsEmpty())
			return {};

		return "Remove the application's encryption setting to use environment-managed storage in '{}'."_f << pEnvironment->m_Name;
	}

	CStr CAppManagerActor::CEnvironmentManager::f_CheckParentApplicationStorage(CApplicationSettings const &_Settings)
	{
		if (_Settings.m_ParentApplication.f_IsEmpty())
			return {};

		if (f_LaunchEnvironmentRemoteStorage(_Settings.m_LaunchEnvironment))
			return "Applications in environment-managed storage cannot have a parent application";

		if (auto *pParent = mp_pThis->mp_Applications.f_FindEqual(_Settings.m_ParentApplication); pParent && f_ApplicationRemoteStorageEnvironment(**pParent))
			return fg_Format("Parent application '{}' keeps its files in environment-managed storage", _Settings.m_ParentApplication);

		return {};
	}

	auto CAppManagerActor::CEnvironmentManager::f_ApplicationRemoteStorageEnvironment(CApplication const &_Application) -> TCSharedPointer<CEnvironment>
	{
		return f_LaunchEnvironmentRemoteStorage(_Application.m_Settings.m_LaunchEnvironment);
	}

	auto CAppManagerActor::CEnvironmentManager::f_LaunchEnvironmentRemoteStorage(CStr const &_LaunchEnvironment) -> TCSharedPointer<CEnvironment>
	{
		if (_LaunchEnvironment.f_IsEmpty())
			return {};

		auto *pFindEnvironment = m_Environments.f_FindEqual(_LaunchEnvironment);
		if (!pFindEnvironment)
			return {};

		if (!fp_EnvironmentUsesRemoteStorage(**pFindEnvironment))
			return {};

		return *pFindEnvironment;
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

	// Refuse staging while the parent is unmounted or closing. Otherwise writes can reach the unencrypted mount point and cleanup can miss
	// the files.
	CStr CAppManagerActor::CEnvironmentManager::f_CheckEnvironmentStagingStorage(CEnvironment const &_Environment)
	{
		CStr Error;
		CAppManagerInterface::EStatusSeverity Severity;
		if (!f_EnvironmentStorageReady(_Environment, Error, Severity))
			return "The storage of environment '{}' is unavailable: {}"_f << _Environment.m_Name << Error;

		return {};
	}

	bool fg_AppManager_PathsOverlap(CStr const &_Left, CStr const &_Right)
	{
		// Compare normalized path strings, without resolving filesystem aliases
		CStr Left = fg_NormalizePath(_Left);
		CStr Right = fg_NormalizePath(_Right);

		return Left == Right || Left.f_StartsWith(Right + "/") || Right.f_StartsWith(Left + "/");
	}

	// Check configured extra mount sources for closed encryption. A bind mount taken before encryption opens would refer to the unencrypted mount point.
	auto CAppManagerActor::CEnvironmentManager::f_EnvironmentMountsReady
		(
			CEnvironment const &_Environment
			, CStr &o_Error
			, CAppManagerInterface::EStatusSeverity &o_Severity
			, CApplication const *_pOpeningEncryption
		)
		-> bool
	{
		if (!_Environment.m_Settings.f_Traits().m_bReportsMounts)
			return true;

		for (auto *pApplications : {&mp_pThis->mp_Applications, &mp_pThis->mp_AddingApplications})
		{
			for (auto &pApplication : *pApplications)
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
					CStr const &EncryptedApplication = pRootApplication ? pRootApplication->m_Name : Application.m_Name;
					o_Error = "Mount '{}' overlaps the storage of application '{}', whose encryption is not open"_f << *pMount << EncryptedApplication;
					o_Severity = CAppManagerInterface::EStatusSeverity_Warning;
					return false;
				}
			}
		}

		return true;
	}
}
