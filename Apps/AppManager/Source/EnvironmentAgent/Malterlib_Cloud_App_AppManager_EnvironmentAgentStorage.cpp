// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Cryptography/RandomID>
#include <Mib/Concurrency/LogError>
#include <Mib/Cloud/FileTransfer>

#ifdef DPlatformFamily_macOS
#	include <sys/param.h>
#	include <sys/mount.h>
#endif

#include "../Malterlib_Cloud_App_AppManager.h"
#include "../EnvironmentTypes/Malterlib_Cloud_App_AppManager_EnvironmentVMConfig.h"

namespace NMib::NCloud::NAppManager
{
#ifdef DPlatformFamily_macOS
	namespace
	{
		struct CDataVolumeState
		{
			bool m_bMounted = false;
			bool m_bIgnoresOwners = false;
		};

		TCFuture<CDataVolumeState> fg_GetDataVolumeState(CStr _DataRoot)
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_return co_await
				(
					g_Dispatch(BlockingActorCheckout) / [_DataRoot]()
					{
						CDataVolumeState State;
						struct statfs Info = {};
						State.m_bMounted = statfs(_DataRoot.f_GetStr(), &Info) == 0 && _DataRoot == Info.f_mntonname;
						State.m_bIgnoresOwners = State.m_bMounted && (Info.f_flags & MNT_IGNORE_OWNERSHIP);

						return State;
					}
				)
			;
		}

		// The volume name is reserved for the data disk, so a system image must not contain a volume with this name
		TCFuture<void> fg_PrepareEnvironmentDataVolume(TCActor<CProcessLauncherActor> _Launcher, CStr _DataRoot)
		{
			CDataVolumeState State = co_await fg_GetDataVolumeState(_DataRoot);
			if (!State.m_bMounted)
			{
				// The host formats the disk before the VM starts. Formatting it here would lose data when it only failed to mount.
				co_await (fg_RunDiskTool(_Launcher, "/usr/sbin/diskutil", {"mount", CFile::fs_GetFile(_DataRoot)}) % "The data volume could not be mounted");

				State = co_await fg_GetDataVolumeState(_DataRoot);
				if (!State.m_bMounted)
					co_return DMibErrorInstance(fg_Format("The data volume did not mount at '{}'", _DataRoot));
			}

			// A fresh system disk can mount the existing volume with ownership disabled. Enable ownership for each guest installation before
			// using per-application accounts.
			if (State.m_bIgnoresOwners)
				co_await (fg_RunDiskTool(_Launcher, "/usr/sbin/diskutil", {"enableOwnership", _DataRoot}) % "Failed to enable ownership on the data volume");

			co_return {};
		}
	}
#endif

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_EnsureDataRoot()
	{
		if (mp_DataRoot.f_IsEmpty())
			co_return DMibErrorInstance("The environment has no managed application storage");

		if (mp_bDataRootReady)
			co_return {};

		if (mp_bDataRootPreparing)
			co_return co_await mp_OnDataRootReady.f_Insert().f_Future();

		mp_bDataRootPreparing = true;

		bool bReady = false;
		auto Cleanup = g_OnScopeExit / [&, this]
			{
				mp_bDataRootPreparing = false;
				mp_bDataRootReady = bReady;
				auto Waiters = fg_Move(mp_OnDataRootReady);
				for (auto &Promise : Waiters)
				{
					if (bReady)
						Promise.f_SetResult();
					else
						Promise.f_SetException(DMibErrorInstance("Failed to prepare the environment application storage"));
				}
			}
		;

		bool bVolume = false;
#ifdef DPlatformFamily_macOS
		if (!mp_bContainer)
		{
			bVolume = true;
			co_await (fg_PrepareEnvironmentDataVolume(mp_pThis->mp_Shutdown.f_Launcher(), mp_DataRoot) % "Failed to prepare the environment application storage");
		}
#endif

		if (!bVolume)
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [DataRoot = mp_DataRoot]()
						{
							if (!CFile::fs_FileExists(DataRoot, EFileAttrib_Directory))
								CFile::fs_CreateDirectory(DataRoot);
						}
					)
					% "Failed to prepare the environment application storage"
				)
			;
		}

		bReady = true;

		co_return {};
	}

	// Call this before application files get owners or are used. The host asks for that only after it has installed the tools for accounts.
	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::f_EnsureApplicationAccounts()
	{
		co_await f_EnsureDataRoot();

		auto AccountsTurn = co_await mp_AccountsSequencer.f_Sequence();
		if (mp_bAccountsRestored)
			co_return {};

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			mp_bAccountsRestored = co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [DataRoot = mp_DataRoot, bOnlyUnavailable = mp_bAccountsChecked]()
						{
							return fsp_RestoreApplicationAccounts(DataRoot, bOnlyUnavailable);
						}
					)
					% "Failed to restore the accounts of the applications in the environment storage"
				)
			;
		}

		mp_bAccountsChecked = true;

		co_return {};
	}

	CStr CAppManagerActor::CEnvironmentAgentRole::fp_ApplicationDirectory(CStr const &_Name)
	{
		return mp_DataRoot / "App" / _Name;
	}

	namespace
	{
		struct COptionalFuture
		{
			COptionalFuture(TCFuture<void> &&_Future);
			COptionalFuture(COptionalFuture &&_Other) = default;
			~COptionalFuture();

			TCFuture<void> m_Future;
		};

		COptionalFuture::COptionalFuture(TCFuture<void> &&_Future)
			: m_Future(fg_Move(_Future))
		{
		}

		COptionalFuture::~COptionalFuture()
		{
			if (m_Future.f_IsValid())
				m_Future.f_DiscardResult();
		}
	}

	auto CAppManagerActor::CEnvironmentAgentRole::CInterface::f_StageApplicationFiles(CApplicationStage _Stage) -> TCFuture<CApplicationStageResult>
	{
		auto pThis = m_pThis;

		if (!CVersionManager::fs_IsValidApplicationName(_Stage.m_Name))
			co_return DMibErrorInstance("'{}' is not a valid application name"_f << _Stage.m_Name);

		if (!_Stage.m_FilesGenerator || !_Stage.m_FilesGenerator->f_IsValid())
			co_return DMibErrorInstance("No file generator was supplied for application staging");

		co_await pThis->mp_pEnvironmentAgent->f_EnsureApplicationAccounts();

		// Wait for active work on the files before cleaning old stages
		auto FilesTurn = co_await pThis->mp_pEnvironmentAgent->fp_SequenceFiles(_Stage.m_Name);

		CApplicationStageResult Result;
		Result.m_StageID = fg_FastRandomID();
		Result.m_Directory = pThis->mp_pEnvironmentAgent->fp_ApplicationDirectory(_Stage.m_Name);
		Result.m_StageDirectory = Result.m_Directory / "TempVersion" / Result.m_StageID;

		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [Directory = Result.m_Directory, StageDirectory = Result.m_StageDirectory]()
						{
							CStr StageRoot = Directory / "TempVersion";
							if (CFile::fs_FileExists(StageRoot))
								CFile::fs_DeleteDirectoryRecursive(StageRoot);

							CFile::fs_CreateDirectory(StageDirectory);
						}
					)
					% "Failed to prepare the application stage directory"
				)
			;
		}

		auto &StageReceive = pThis->mp_pEnvironmentAgent->mp_StageReceives[Result.m_StageID];
		StageReceive.m_Name = _Stage.m_Name;
		StageReceive.m_StageDirectory = Result.m_StageDirectory;
		StageReceive.m_Receive = fg_ConstructActor<CFileTransferReceive>
			(
				Result.m_StageDirectory
				, EFileAttrib_UnixAttributesValid
				| EFileAttrib_UserRead
				| EFileAttrib_UserWrite
				| EFileAttrib_UserExecute
				| EFileAttrib_GroupRead
				| EFileAttrib_GroupExecute
				| EFileAttrib_EveryoneRead
				| EFileAttrib_EveryoneExecute
				, EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid
			)
		;

		auto ReceiveFilesFuture = StageReceive.m_Receive
			(
				&CFileTransferReceive::f_ReceiveFiles
				, CFileTransferSendDownloadFile::fs_TranslateGenerator<CFileTransferSendDownloadFile>(fg_Move(*_Stage.m_FilesGenerator))
				, _Stage.m_QueueSize
				, CFileTransferReceive::EReceiveFlag_DeleteExisting
			)
			.f_Call()
		;

		CApplicationSettings StageSettings;
		StageSettings.m_RunAsUser = _Stage.m_RunAsUser;
		StageSettings.m_RunAsGroup = _Stage.m_RunAsGroup;
		StageSettings.m_bRunAsUserHasShell = _Stage.m_bRunAsUserHasShell;

		TCFuture<void> FinishedFuture = pThis->mp_pEnvironmentAgent->fp_FinishStage(Result.m_StageID, StageSettings, Result.m_Directory, fg_Move(ReceiveFilesFuture));

		Result.m_fFinish = g_ActorFunctor
			(
				g_ActorSubscription / [pThis, StageID = Result.m_StageID]() -> TCFuture<void>
				{
					co_return co_await pThis->mp_pEnvironmentAgent->fp_AbortStage(StageID);
				}
			)
			/ [Future = COptionalFuture{fg_Move(FinishedFuture)}, AllowDestroy = g_AllowWrongThreadDestroy]() mutable -> TCFuture<void>
			{
				return fg_Move(Future.m_Future);
			}
		;

		co_return fg_Move(Result);
	}

	auto CAppManagerActor::CEnvironmentAgentRole::fp_FinishStage(CStr _StageID, CApplicationSettings _Settings, CStr _Directory, TCFuture<CFileTransferResult> _ReceiveFilesFuture)
		-> TCFuture<void>
	{
		auto ReceiveResult = co_await fg_Move(_ReceiveFilesFuture).f_Wrap();

		auto *pStageReceive = mp_StageReceives.f_FindEqual(_StageID);
		if (!pStageReceive)
			co_return DMibErrorInstance("The application staging was aborted");

		auto Receive = fg_Move(pStageReceive->m_Receive);
		CStr StageDirectory = fg_Move(pStageReceive->m_StageDirectory);
		mp_StageReceives.f_Remove(_StageID);

		if (Receive)
			co_await fg_Move(Receive).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage receive");

		if (!ReceiveResult)
		{
			co_await fsp_DeleteStageDirectory(StageDirectory);

			co_return DMibErrorInstance("Failed to receive the staged application files: {}"_f << ReceiveResult.f_GetExceptionStr());
		}

		TCAsyncResult<void> OwnerResult;
		{
			auto AccountsTurn = co_await mp_AccountsSequencer.f_Sequence();
			auto BlockingActorCheckout = fg_BlockingActor();

			OwnerResult = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [StageDirectory, _Settings, _Directory, pUniqueUserGroup = mp_pThis->mp_pUniqueUserGroup]()
					{
						fsp_CreateApplicationAccounts
							(
								_Settings
								, [](CStr const &_Info)
								{
									DMibLogWithCategory(Malterlib/Cloud/AppManager, Info, "Environment agent stage: {}", _Info);
								}
								, _Directory
								, pUniqueUserGroup
							)
						;

						CStr User = pUniqueUserGroup->f_GetUser(_Settings.m_RunAsUser);
						CStr Group = pUniqueUserGroup->f_GetGroup(_Settings.m_RunAsGroup);
						fsp_SetDirectoryOwnerSkippingLinks(StageDirectory, User, Group);
					}
				)
				.f_Wrap()
			;
		}

		if (!OwnerResult)
		{
			co_await fsp_DeleteStageDirectory(StageDirectory);

			co_return DMibErrorInstance("Failed to set ownership of the staged application files. {}"_f << OwnerResult.f_GetExceptionStr());
		}

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::fp_AbortStage(CStr _StageID)
	{
		auto *pStageReceive = mp_StageReceives.f_FindEqual(_StageID);
		if (!pStageReceive)
			co_return {};

		auto Receive = fg_Move(pStageReceive->m_Receive);
		CStr Name = fg_Move(pStageReceive->m_Name);
		CStr StageDirectory = fg_Move(pStageReceive->m_StageDirectory);
		mp_StageReceives.f_Remove(_StageID);

		DMibLogWithCategory(Malterlib/Cloud/AppManager, Error, "Aborted staging of application '{}'", Name);

		if (Receive)
			co_await fg_Move(Receive).f_Destroy().f_Wrap() > fg_LogError("Malterlib/Cloud/AppManager", "Failed to destroy the application stage receive");

		co_await fsp_DeleteStageDirectory(StageDirectory);

		co_return {};
	}

	void CAppManagerActor::CEnvironmentAgentRole::f_DestroyStageReceives(TCFutureVector<void> &o_Destroys)
	{
		for (auto &StageReceive : mp_StageReceives)
		{
			if (StageReceive.m_Receive)
				fg_Move(StageReceive.m_Receive).f_Destroy() > o_Destroys;
		}
		mp_StageReceives.f_Clear();
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::fsp_DeleteStageDirectory(CStr _StageDirectory)
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				g_Dispatch(BlockingActorCheckout) / [_StageDirectory]()
				{
					if (CFile::fs_FileExists(_StageDirectory))
						CFile::fs_DeleteDirectoryRecursive(_StageDirectory);
				}
			)
			.f_Wrap()
			> fg_LogError("Malterlib/Cloud/AppManager", "Failed to delete the unfinished application stage")
		;

		co_return {};
	}

	// Work on the files of an application takes turns, and can outlast the wait of the host
	TCFuture<CActorSubscription> CAppManagerActor::CEnvironmentAgentRole::fp_SequenceFiles(CStr _Name)
	{
		auto &pSequencer = mp_FilesSequencers[_Name.f_LowerCase()];
		if (!pSequencer)
			pSequencer = fg_Construct("AppManagerActor EnvironmentAgentFiles");

		co_return co_await pSequencer->f_Sequence();
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_ApplyApplicationFiles(CApplicationApply _Apply)
	{
		auto pThis = m_pThis;

		if (!CVersionManager::fs_IsValidApplicationName(_Apply.m_Name))
			co_return DMibErrorInstance("'{}' is not a valid application name"_f << _Apply.m_Name);

		co_await pThis->mp_pEnvironmentAgent->f_EnsureApplicationAccounts();

		CStr Directory = pThis->mp_pEnvironmentAgent->fp_ApplicationDirectory(_Apply.m_Name);

		auto FilesTurn = co_await pThis->mp_pEnvironmentAgent->fp_SequenceFiles(_Apply.m_Name);

		// Refuse before an application that still runs is stopped
		{
			auto BlockingActorCheckout = fg_BlockingActor();

			co_await
				(
					(
						g_Dispatch(BlockingActorCheckout) / [StageID = _Apply.m_StageID, bFailOnExisting = _Apply.m_bFailOnExisting, Directory]()
						{
							fsp_CheckStagedApplicationFiles(StageID, bFailOnExisting, Directory);
						}
					)
					% "Failed to apply the staged application files"
				)
			;
		}

		// The host can take an application for stopped that it couldn't stop while this agent was disconnected
		co_await (pThis->mp_pEnvironmentAgent->fp_StopApplication(_Apply.m_Name, false) % "Failed to stop the application before its files are replaced");

		auto AccountsTurn = co_await pThis->mp_pEnvironmentAgent->mp_AccountsSequencer.f_Sequence();
		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [Apply = fg_Move(_Apply), Directory, pUniqueUserGroup = pThis->mp_pUniqueUserGroup]()
					{
						fsp_ApplyStagedApplicationFiles(Apply, Directory, pUniqueUserGroup);
					}
				)
				% "Failed to apply the staged application files"
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_DiscardApplicationStage(CStr _Name, CStr _StageID)
	{
		auto pThis = m_pThis;

		if (!CVersionManager::fs_IsValidApplicationName(_Name))
			co_return DMibErrorInstance("'{}' is not a valid application name"_f << _Name);

		if (pThis->mp_pEnvironmentAgent->mp_DataRoot.f_IsEmpty())
			co_return DMibErrorInstance("The environment has no managed application storage");

		bool bValidStageID = !_StageID.f_IsEmpty();
		for (ch8 const *pChar = _StageID.f_GetStr(); *pChar; ++pChar)
		{
			ch8 Char = *pChar;
			if (!((Char >= 'a' && Char <= 'z') || (Char >= 'A' && Char <= 'Z') || (Char >= '0' && Char <= '9')))
				bValidStageID = false;
		}

		if (!bValidStageID)
			co_return DMibErrorInstance("'{}' is not a valid application stage id"_f << _StageID);

		auto FilesTurn = co_await pThis->mp_pEnvironmentAgent->fp_SequenceFiles(_Name);

		CStr StageRoot = pThis->mp_pEnvironmentAgent->fp_ApplicationDirectory(_Name) / "TempVersion";

		auto BlockingActorCheckout = fg_BlockingActor();

		// Delete only the requested stage. A later update can have staged another version under the same root.
		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [StageRoot, StageDirectory = StageRoot / _StageID]()
					{
						if (CFile::fs_FileExists(StageDirectory))
							CFile::fs_DeleteDirectoryRecursive(StageDirectory);

						if (CFile::fs_FileExists(StageRoot) && CFile::fs_FindFiles(StageRoot / "*").f_IsEmpty())
							CFile::fs_DeleteDirectory(StageRoot);
					}
				)
				% "Failed to discard the application stage"
			)
		;

		co_return {};
	}

	TCFuture<void> CAppManagerActor::CEnvironmentAgentRole::CInterface::f_RemoveApplicationStorage(CStr _Name)
	{
		auto pThis = m_pThis;

		if (!CVersionManager::fs_IsValidApplicationName(_Name))
			co_return DMibErrorInstance("'{}' is not a valid application name"_f << _Name);

		co_await pThis->mp_pEnvironmentAgent->f_EnsureDataRoot();

		auto FilesTurn = co_await pThis->mp_pEnvironmentAgent->fp_SequenceFiles(_Name);

		// Require the agent's own application entry to be stopped before deleting storage. A stop issued by the host while disconnected may
		// never have reached the agent.
		if (pThis->mp_Applications.f_FindEqual(_Name))
			co_return DMibErrorInstance("Stop application '{}' in the environment before deleting its storage"_f << _Name);

		CStr Directory = pThis->mp_pEnvironmentAgent->fp_ApplicationDirectory(_Name);

		// An update that the host gave up can still be transferring files
		TCVector<CStr> StageIDs;
		for (auto &StageReceive : pThis->mp_pEnvironmentAgent->mp_StageReceives)
		{
			if (StageReceive.m_Name.f_LowerCase() == _Name.f_LowerCase())
				StageIDs.f_Insert(pThis->mp_pEnvironmentAgent->mp_StageReceives.fs_GetKey(StageReceive));
		}

		for (auto &StageID : StageIDs)
		{
			co_await pThis->mp_pEnvironmentAgent->fp_AbortStage(StageID).f_Wrap()
				> fg_LogError("Malterlib/Cloud/AppManager", "Failed to abort the staging of an application that is removed")
			;
		}

		auto BlockingActorCheckout = fg_BlockingActor();

		co_await
			(
				(
					g_Dispatch(BlockingActorCheckout) / [Directory]()
					{
						if (CFile::fs_FileExists(Directory))
							CFile::fs_DeleteDirectoryRecursive(Directory);
					}
				)
				% "Failed to remove the application storage"
			)
		;

		co_return {};
	}
}
