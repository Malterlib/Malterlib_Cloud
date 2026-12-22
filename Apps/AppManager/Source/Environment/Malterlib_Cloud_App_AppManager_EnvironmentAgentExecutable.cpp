// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "../Malterlib_Cloud_App_AppManager.h"

namespace NMib::NCloud::NAppManager
{
	namespace
	{
		auto fg_InstallEnvironmentAgent(TCVector<CStr> const &_Candidates, CStr const &_AgentDirectory, CStr const &_DeploymentSettings, bool _bContainer) -> CStr
		{
			CStr Source;
			for (auto &Candidate : _Candidates)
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
			auto fReadVersionName = [&]() -> CStr
				{
					Files.f_Clear();
					auto Candidates = fg_CreateVector<CStr>(ExecutableName, "MalterlibHelper", CFile::fs_GetFileNoExt(ExecutableName) + "VersionInfo.json");
#ifdef DMibLLVMSanitizerRuntime
					Candidates.f_Insert(DMibLLVMSanitizerRuntime);
#endif
					for (auto &File : Candidates)
					{
						if (CFile::fs_FileExists(SourceDirectory / File, EFileAttrib_File))
							Files.f_Insert(File);
					}

					CStr VersionData = _DeploymentSettings;
					for (auto &File : Files)
						VersionData += "\n{}:{}:{}"_f << File << CFile::fs_GetFileSize(SourceDirectory / File) << CFile::fs_GetWriteTime(SourceDirectory / File).f_GetSeconds();

					return NCryptography::CHash_SHA256::fs_DigestFromData(VersionData.f_GetStr(), VersionData.f_GetLen()).f_GetString().f_Left(32);
				}
			;

			CStr VersionName;
			try
			{
				VersionName = fReadVersionName();
			}
			catch (CException const &_Exception)
			{
				DMibError("Failed to read the agent files in '{}': {}"_f << SourceDirectory << _Exception);
			}

			CStr VersionDirectory = _AgentDirectory / VersionName;
			CStr CurrentLink = _AgentDirectory / "Current";

			// The container runtime can mount the agent directory as a different user, so make the directory readable and traversable for
			// that user.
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
				if (!CFile::fs_FileExists(_AgentDirectory, EFileAttrib_Directory))
					CFile::fs_CreateDirectory(_AgentDirectory);
				CFile::fs_SetAttributes(_AgentDirectory, DirectoryAttributes);

				if (!CFile::fs_FileExists(VersionDirectory, EFileAttrib_Directory))
				{
					CStr NewDirectory = _AgentDirectory / (".New." + VersionName);
					if (CFile::fs_FileExists(NewDirectory, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
						CFile::fs_DeleteDirectoryRecursive(NewDirectory);

					CFile::fs_CreateDirectory(NewDirectory);
					CFile::fs_SetAttributes(NewDirectory, DirectoryAttributes);

					for (auto &File : Files)
						CFile::fs_CopyFile(SourceDirectory / File, NewDirectory / File);

					// An update of the agent application can replace the files at any time
					if (fReadVersionName() != VersionName)
						DMibError("The files in '{}' changed while they were copied"_f << SourceDirectory);

					CFile::fs_WriteStringToFile(NewDirectory / "AppManagerSettings.json", _DeploymentSettings);

					CFile::fs_RenameFile(NewDirectory, VersionDirectory);
				}

				if (_bContainer)
				{
					if (CFile::fs_FileExists(CurrentLink, EFileAttrib_Link))
						PreviousVersion = CFile::fs_GetFile(CFile::fs_ResolveSymbolicLink(CurrentLink));

					if (PreviousVersion != VersionName)
					{
						CStr NewLink = _AgentDirectory / ".NewCurrent";
						if (CFile::fs_FileExists(NewLink, EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link))
							CFile::fs_DeleteFile(NewLink);

						CFile::fs_CreateSymbolicLink(VersionName, NewLink, EFileAttrib_Directory, ESymbolicLinkFlag_Relative);
						CFile::fs_AtomicReplaceFile(NewLink, CurrentLink);
					}
				}
			}
			catch (CException const &_Exception)
			{
				DMibError("Failed to install the agent files in '{}': {}"_f << _AgentDirectory << _Exception);
			}

			// Retain old agent files while a container may still be using them.
			for (auto &Entry : CFile::fs_FindFiles(_AgentDirectory / "*", EFileAttrib_Directory | EFileAttrib_File | EFileAttrib_Link, false, false))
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
				catch ([[maybe_unused]] CException const &_Exception)
				{
					DMibLogWithCategory(Malterlib/Cloud/AppManager, Warning, "Failed to remove old agent files at '{}'. {}", Entry, _Exception);
				}
			}

			return VersionDirectory / ExecutableName;
		}
	}

	// Identify the agent with a settings file beside its executable. Environment variables could be inherited by applications the agent
	// launches.
	CStr CAppManagerActor::CEnvironmentManager::fp_GetAgentDeploymentSettings(CEnvironment const &_Environment)
	{
		auto Traits = _Environment.m_Settings.f_Traits();

		CEJsonSorted SettingsJson(EJsonType_Object);
		SettingsJson["EnvironmentAgent"] = true;
		SettingsJson["EnvironmentContainer"] = Traits.m_bHasContainer;
		SettingsJson["EnvironmentLocal"] = !Traits.m_bRunsInGuest;
		SettingsJson["EnvironmentHostID"] = mp_pThis->mp_State.m_HostID;
		SettingsJson["UserGroupNameTransform"] = mp_pThis->mp_pUniqueUserGroup->m_UserGroupNameTransform;

		if (fp_EnvironmentUsesRemoteStorage(_Environment))
			SettingsJson["EnvironmentDataRoot"] = Traits.m_GuestDataRoot;

		// Keep state separate from a container's read-only agent mount. A VM stores its installed agent inside the guest.
		if (Traits.m_bHasContainer)
			SettingsJson["EnvironmentStateRoot"] = Traits.m_GuestDataRoot / "Agent";
		else if (!Traits.m_bRunsInGuest)
			SettingsJson["EnvironmentStateRoot"] = f_GetEnvironmentStorageDirectory(_Environment) / "State";

		return SettingsJson.f_ToString();
	}

	TCFuture<CStr> CAppManagerActor::CEnvironmentManager::fp_InstallEnvironmentAgent(TCSharedPointer<CEnvironment> _pEnvironment)
	{
		CStr ParentApplication = _pEnvironment->m_Settings.m_ParentApplication;
		auto pCheckedAgentApplication = fp_FindEnvironmentAgentApplication(*_pEnvironment);

		// The settings can change while the owners are checked and the agent is installed
		auto CheckApplications = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					if (auto pException = fp_CheckEnvironmentStartAborted(*_pEnvironment))
						return pException;

					if (CStr Error = fp_CheckEnvironmentAccounts(_pEnvironment->m_Settings); !Error.f_IsEmpty())
						return DMibErrorInstance(Error);

					if (_pEnvironment->m_Settings.m_ParentApplication != ParentApplication || fp_FindEnvironmentAgentApplication(*_pEnvironment) != pCheckedAgentApplication)
						return DMibErrorInstance("The applications that environment '{}' uses changed while it started"_f << _pEnvironment->m_Name);

					return {};
				}
			)
		;

		co_await f_CheckApplicationDirectoryOwners(ParentApplication);
		if (pCheckedAgentApplication)
			co_await f_CheckApplicationDirectoryOwners(pCheckedAgentApplication->m_Name);

		TCVector<CStr> Candidates;

		if (_pEnvironment->m_Settings.m_AgentApplication.f_IsEmpty())
		{
			if (_pEnvironment->m_Settings.f_Traits().m_bRunsInGuest)
				co_return DMibErrorInstance("Environment '{}' has no agent application configured. Set one with --agent-application."_f << _pEnvironment->m_Name);

			Candidates.f_Insert(CFile::fs_GetProgramPath());
		}
		else
		{
			auto pAgentApplication = fp_FindEnvironmentAgentApplication(*_pEnvironment);
			if (!pAgentApplication)
				co_return DMibErrorInstance("Agent application '{}' for environment '{}' is not installed"_f << _pEnvironment->m_Settings.m_AgentApplication << _pEnvironment->m_Name);

			if (f_ApplicationRemoteStorageEnvironment(*pAgentApplication))
			{
				co_return DMibErrorInstance
					(
						"Agent application '{}' for environment '{}' keeps its files in an environment, but the host needs them"_f << pAgentApplication->m_Name << _pEnvironment->m_Name
					)
				;
			}

			// Its files can be incomplete until the update has saved its state
			if (pAgentApplication->m_bUpdateHoldsReboot)
				co_return DMibErrorInstance("Agent application '{}' for environment '{}' is being updated"_f << pAgentApplication->m_Name << _pEnvironment->m_Name);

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

		bool bContainer = _pEnvironment->m_Settings.f_Traits().m_bHasContainer;

		CStr DeploymentSettings = fp_GetAgentDeploymentSettings(*_pEnvironment);
		CStr AgentDirectory = fp_GetEnvironmentAgentDirectory(*_pEnvironment);

		auto BlockingActorCheckout = fg_BlockingActor();

		CStr Executable = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [Candidates = fg_Move(Candidates), AgentDirectory, DeploymentSettings, bContainer]() -> CStr
				{
					return fg_InstallEnvironmentAgent(Candidates, AgentDirectory, DeploymentSettings, bContainer);
				}
			)
		;

		if (Executable.f_IsEmpty())
			co_return DMibErrorInstance("Could not find an agent executable for environment '{}'"_f << _pEnvironment->m_Name);

		co_return Executable;
	}
}
