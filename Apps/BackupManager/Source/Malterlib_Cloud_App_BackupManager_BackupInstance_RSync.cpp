// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_BackupManager_BackupInstance.h"
#include "Malterlib_Cloud_App_BackupManager_BackupInstance_Internal.h"

#include <Mib/Cryptography/RandomID>

namespace NMib::NCloud::NBackupManager
{
	CStr const &CBackupInstance::CInternal::CRSyncContext::f_GetSyncID() const
	{
		return TCMap<CStr, CRSyncContext>::fs_GetKey(*this);
	}

	void CBackupInstance::CInternal::fs_DeleteRSyncTempFiles(TCVector<CStr> const &_TempFileNames)
	{
		for (auto &TempFileName : _TempFileNames)
		{
			try
			{
				if (CFile::fs_FileExists(TempFileName))
					CFile::fs_DeleteFile(TempFileName);
			}
			catch (CExceptionFile const &_Exception)
			{
				[[maybe_unused]] auto &Exception = _Exception;
				DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Failed to cleanup tempfile for rsync: {}", Exception);
			}
		}
	}

	void CBackupInstance::CInternal::f_DiscardRSyncContext(CStr const &_SyncID)
	{
		// _SyncID can refer to the map key that f_Remove destroys.
		CStr SyncID = _SyncID;

		auto pContext = m_RSyncContexts.f_FindEqual(SyncID);
		if (!pContext)
			return;

		TCVector<CStr> TempFiles = fg_Move(pContext->m_TempFileNames);
		m_RSyncContexts.f_Remove(SyncID);

		fs_DeleteRSyncTempFiles(TempFiles);
	}

	void CBackupInstance::CInternal::f_RunRSyncProtocol(CRSyncContext &_Context, CIOByteVector &&_ServerPacket)
	{
		_Context.m_BytesTransferredIn += _ServerPacket.f_GetLen();

		bool bWantOneMoreProcess = true;
		bool bDone = false;
		while (bWantOneMoreProcess)
		{
			CIOByteVector ToSendToServer;

			try
			{
				if
				(
					_Context.m_pClient->f_ProcessPacket
					(
						_ServerPacket
						, ToSendToServer
						, bWantOneMoreProcess
						, [this]
						{
							if (m_pThis->f_IsDestroyed())
								DMibError("Aborted");
						}
					)
				)
				{
					bDone = true;
				}
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Exception running RSync protocol: {}", _Exception.f_GetErrorStr());
				f_DiscardRSyncContext(_Context.f_GetSyncID());
				return;
			}

			_ServerPacket.f_Clear();
			if (!ToSendToServer.f_IsEmpty())
			{
				_Context.m_BytesTransferredOut += ToSendToServer.f_GetLen();

				_Context.m_fRunProtocol(fg_Move(ToSendToServer)) > [this, SyncID = _Context.f_GetSyncID(), iRequest = _Context.m_ReplyQueue.f_AddRequest()]
					(TCAsyncResult<CIOByteVector> &&_ServerPacket)
					{
						auto pContext = m_RSyncContexts.f_FindEqual(SyncID);
						if (!pContext)
							return;

						if (!_ServerPacket)
						{
							if (_ServerPacket.f_HasExceptionType<CExceptionBackupManagerRSyncCancelled>())
								DMibLogWithCategory(Mib/Cloud/BackupManager, Info, "The backup client cancelled rsync. {}", _ServerPacket.f_GetExceptionStr());
							else
								DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Failed run RSync protocol: {}", _ServerPacket.f_GetExceptionStr());

							f_DiscardRSyncContext(SyncID);
							return;
						}

						pContext->m_ReplyQueue.f_AddReply(iRequest, fg_Move(*_ServerPacket));
						while (pContext)
						{
							auto Reply = pContext->m_ReplyQueue.f_TakeReply();
							if (!Reply)
								break;

							f_RunRSyncProtocol(*pContext, fg_Move(*Reply));

							pContext = m_RSyncContexts.f_FindEqual(SyncID); // A failed transfer discards its context.
						}
					}
				;
			}
		}

		if (bDone)
		{
			try
			{
				_Context.m_File.f_Flush(true);
				auto ActualDigest = CFile::fs_GetFileChecksum_SHA256(_Context.m_StagingFileName);
				if (_Context.m_ExpectedDigest && *_Context.m_ExpectedDigest != ActualDigest)
				{
					_Context.m_bFailedHash = true;

					DMibLogWithCategory
						(
							Mib/Cloud/BackupManager
							, Error
							, "The digest of '{}' is {} after rsync. Expected {}"
							, _Context.m_RelativeFileName
							, ActualDigest
							, *_Context.m_ExpectedDigest
						)
					;
				}

				_Context.m_bCompleted = true;
			}
			catch (CException const &_Exception)
			{
				DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Exception running RSync protocol: {}", _Exception.f_GetErrorStr());
				f_DiscardRSyncContext(_Context.f_GetSyncID());
				return;
			}

			fg_Move(_Context.m_fRunProtocol).f_Destroy() >
				[
					RelativeFileName = _Context.m_RelativeFileName
					, BytesTransferredIn = _Context.m_BytesTransferredIn
					, BytesTransferredOut = _Context.m_BytesTransferredOut
					, FileLength = _Context.m_FileLength
				]
				(TCAsyncResult<void> &&_Result) mutable
				{
					(void)RelativeFileName;
					(void)BytesTransferredIn;
					(void)BytesTransferredOut;
					(void)FileLength;

					[[maybe_unused]] uint64 BytesTransferred = BytesTransferredIn + BytesTransferredOut;
					if (BytesTransferred == 0)
						BytesTransferred = 1;

					DMibLogWithCategory
						(
							Mib/Cloud/BackupManager
							, Debug
							, "RSync protocol finished for file '{}':   {} incoming bytes   {} outgoing bytes   {fe1} speedup"
							, RelativeFileName
							, BytesTransferredIn
							, BytesTransferredOut
							, fp64(FileLength) / fp64(BytesTransferred)
						)
					;

					if (!_Result)
					{
						DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Failed destroy RSync protocol: {}", _Result.f_GetExceptionStr());
						return;
					}
				}
			;
		}
	}

	auto CBackupInstance::CInternal::f_StartRSyncShared
		(
			FRunRSyncProtocol _fRunProtocol
			, CStr _FileName
			, CStr _OldFileName
			, CStr _TempFileName
			, CStr _RelativeFileName
			, uint64 _FileLength
			, EDirectoryManifestSyncFlag _SyncFlags
			, CStr *o_pRSyncID
			, TCFunctionMovable<TCFuture<void> (TCAsyncResult<void> const &_Result)> _fOnDone
			, TCOptional<NCryptography::CHashDigest_SHA256> _ExpectedDigest
			, uint32 _ProtocolVersion
		)
		-> TCFuture<TCActorSubscriptionWithID<>>
	{
		CStr RSyncID = fg_RandomID(m_RSyncContexts);
		*o_pRSyncID = RSyncID;
		auto &RSyncContext = m_RSyncContexts[RSyncID];

		RSyncContext.m_ExpectedDigest = _ExpectedDigest;

		auto ActorSubscription = g_ActorSubscription / [=, this, fOnDone = fg_Move(_fOnDone)]() mutable -> TCFuture<void>
			{
				TCVector<CStr> TempFiles;

				bool bFailedHash = false;
				bool bGeneralFailure = false;
				bool bIncomplete = false;

				auto pRsyncContext = m_RSyncContexts.f_FindEqual(RSyncID);

				TCFuture<void> DestroyFuture;

				if (pRsyncContext)
				{
					bFailedHash = pRsyncContext->m_bFailedHash;
					bIncomplete = !pRsyncContext->m_bCompleted;

					TempFiles = fg_Move(pRsyncContext->m_TempFileNames);
					DestroyFuture = fg_Move(pRsyncContext->m_fRunProtocol).f_Destroy();

					try
					{
						pRsyncContext->m_pClient.f_Clear();
						pRsyncContext->m_File.f_Close();
						pRsyncContext->m_SourceFile.f_Close();
						pRsyncContext->m_TempFile.f_Close();

						if (!bIncomplete && !bFailedHash)
						{
							CFile::fs_AtomicReplaceFile(pRsyncContext->m_StagingFileName, pRsyncContext->m_AbsoluteFileName);

							// The cached handle still points to the old file. Discard it while the context holds the file's sequencer
							// so the next append opens the replacement.
							m_AppendStates.f_Remove(pRsyncContext->m_RelativeFileName);
						}
					}
					catch (CExceptionFile const &_Exception)
					{
						[[maybe_unused]] auto &Exception = _Exception;
						DMibLogWithCategory(Mib/Cloud/BackupManager, Error, "Failed to close rsync files or replace the backup file. {}", Exception);
						bGeneralFailure = true;
					}
				}
				else
				{
					bGeneralFailure = true;
					DestroyFuture = g_Void;
				}

				m_RSyncContexts.f_Remove(RSyncID);

				fs_DeleteRSyncTempFiles(TempFiles);

				auto DestroyResult = co_await fg_Move(DestroyFuture).f_Wrap();

				if (bGeneralFailure)
				{
					TCAsyncResult<void> Result;
					Result.f_SetException(DMibErrorInstanceBackupManagerHashMismatch("General failure for RSync"));
					fg_CallSafe(fg_Move(fOnDone), Result).f_DiscardResult();
					co_return fg_Move(Result);
				}
				else if (bIncomplete)
				{
					TCAsyncResult<void> Result;
					Result.f_SetException(DMibErrorInstanceBackupManagerHashMismatch("RSync ended before the transfer completed"));
					fg_CallSafe(fg_Move(fOnDone), Result).f_DiscardResult();
					co_return fg_Move(Result);
				}
				else if (bFailedHash)
				{
					TCAsyncResult<void> Result;
					Result.f_SetException(DMibErrorInstanceBackupManagerHashMismatch("Digest does not match after RSync"));
					fg_CallSafe(fg_Move(fOnDone), Result).f_DiscardResult();
					co_return fg_Move(Result);
				}
				else if (!DestroyResult)
				{
					fg_CallSafe(fg_Move(fOnDone), DestroyResult).f_DiscardResult();
					co_return fg_Move(DestroyResult);
				}
				else
					co_await fg_CallSafe(fg_Move(fOnDone), DestroyResult);

				co_return {};
			}
		;

		auto Subscription = co_await f_SequenceSyncs(_RelativeFileName);

		do
		{
			auto CatpureScope = co_await g_CaptureExceptions;

			auto pRsyncContext = m_RSyncContexts.f_FindEqual(RSyncID);
			if (!pRsyncContext)
				break;

			auto &RSyncContext = *pRsyncContext;

			RSyncContext.m_SequenceSyncsCleanup = fg_Move(Subscription);

			if (CFile::fs_FileExists(_FileName, EFileAttrib_Directory))
				CFile::fs_DeleteDirectoryRecursive(_FileName);
			else if (CFile::fs_FileExists(_FileName, EFileAttrib_Link))
				CFile::fs_DeleteFile(_FileName);

			ERSyncFlag RSyncFlags = ERSyncFlag_ClientTruncateOutput;

			if (_ProtocolVersion >= EBackupManagerProtocolVersion_UseSHA256)
				RSyncFlags |= ERSyncFlag_UseSHA256;

			// Keep staging files on the destination file system so they can be renamed into place. Store them outside Files so cleanup cannot delete backup data.
			// A resumed backup can inherit staging files after a crash. Clean up once, before this instance starts its first transfer.
			CStr StagingDirectory = CFile::fs_AppendPath(m_BackupDirectory, CStr{"RSyncStaging"});
			if (!m_bRSyncStagingCleaned)
			{
				m_bRSyncStagingCleaned = true;
				try
				{
					if (CFile::fs_FileExists(StagingDirectory))
						CFile::fs_DeleteDirectoryRecursive(StagingDirectory);
				}
				catch (CExceptionFile const &_Exception)
				{
					DMibLogWithCategory(Mib/Cloud/BackupManager, Warning, "Failed to delete abandoned rsync staging files: {}", _Exception);
				}
			}
			CFile::fs_CreateDirectory(StagingDirectory);

			CStr StagingFileName = CFile::fs_AppendPath(StagingDirectory, fg_Format("{}.rsync", fg_FastRandomID()));

			RSyncContext.m_TempFileNames.f_Insert(_TempFileName);
			RSyncContext.m_TempFileNames.f_Insert(StagingFileName);

			CFile::fs_CreateDirectory(CFile::fs_GetPath(_FileName));

			RSyncContext.m_RelativeFileName = _RelativeFileName;
			RSyncContext.m_AbsoluteFileName = _FileName;
			RSyncContext.m_StagingFileName = StagingFileName;
			RSyncContext.m_FileLength = _FileLength;
			[[maybe_unused]] bool bUseOld = false;
			bool bNewExists = CFile::fs_FileExists(_FileName, EFileAttrib_File);
			bool bOldExists = !_OldFileName.f_IsEmpty() && CFile::fs_FileExists(_OldFileName, EFileAttrib_File);

			// Writing in place could also change the backup in Latest because the current file can be a hard link to that backup.
			RSyncContext.m_File.f_Open(StagingFileName, EFileOpen_Read | EFileOpen_Write | EFileOpen_DontTruncate | EFileOpen_ShareAll);
			if (bNewExists || bOldExists)
			{
				bUseOld = !bNewExists;
				RSyncContext.m_SourceFile.f_Open(bNewExists ? _FileName : _OldFileName, EFileOpen_Read | EFileOpen_ShareAll);
				RSyncContext.m_pClient = fg_Construct
					(
						RSyncContext.m_SourceFile
						, RSyncContext.m_File
						, 256
						, 4 * 1024 * 1024
						, 8 * 1024 * 1024
						, mcp_QueueSize
						, nullptr
						, RSyncFlags
						, _FileLength
						, CActorDistributionManager::mc_MaxMessageSize - CActorDistributionManager::mc_RemoteCallOverhead
					)
				;
			}
			else
			{
				RSyncContext.m_TempFile.f_Open(_TempFileName, EFileOpen_Read | EFileOpen_Write | EFileOpen_DontTruncate | EFileOpen_ShareAll);
				RSyncContext.m_pClient = fg_Construct
					(
						RSyncContext.m_File
						, RSyncContext.m_File
						, 256
						, 4 * 1024 * 1024
						, 8 * 1024 * 1024
						, mcp_QueueSize
						, &RSyncContext.m_TempFile
						, RSyncFlags
						, _FileLength
						, CActorDistributionManager::mc_MaxMessageSize - CActorDistributionManager::mc_RemoteCallOverhead
					)
				;
			}

			DMibLogWithCategory
				(
					Mib/Cloud/BackupManager
					, Debug
					, "Start RSync protocol for file '{}' {}"
					"\n    FileName: {}"
					"\n    OldFileName: {}"
					"\n    Size: {}   UseOld: {}   bNewExists: {}   bOldExists: {}"
					, _RelativeFileName
					, (_SyncFlags & EDirectoryManifestSyncFlag_Append) != 0 ? "Append" : ""
					, _FileName
					, _OldFileName
					, _FileLength
					, bUseOld
					, bNewExists
					, bOldExists
				)
			;

			RSyncContext.m_fRunProtocol = fg_Move(_fRunProtocol);

			f_RunRSyncProtocol(RSyncContext, {});
		}
		while (false)
			;

		co_return fg_Move(ActorSubscription);
	}

	TCFuture<TCActorSubscriptionWithID<>> CBackupInstance::f_StartRSync(CStr _FileName, CManifestFile _ManifestFile, FRunRSyncProtocol _fRunProtocol)
	{
		auto ProtocolVersion = fg_GetCallingHostInfo().f_GetProtocolVersion();

		CStr ManifestError;
		if (!CBackupManagerBackup::fs_ManifestFileValid(_FileName, _ManifestFile, ManifestError))
			co_return DMibErrorInstance("Manifest change for '{}' is invalid: {}"_f << _FileName << ManifestError);

		auto &Internal = *mp_pInternal;

		if (auto pException = Internal.f_CheckFileName(_FileName, nullptr))
			co_return fg_Move(pException);

		CStr FileName = Internal.f_GetCurrentPath(_FileName);
		CStr OldFileName = Internal.f_GetLatestPath(_FileName);
		CStr TempFileName = fg_Format("{}.{}.tmp", FileName, fg_FastRandomID());
		CStr RSyncID;

		auto Result = co_await Internal.f_StartRSyncShared
			(
				fg_Move(_fRunProtocol)
				, FileName
				, OldFileName
				, TempFileName
				, _FileName
				, _ManifestFile.m_Length
				, _ManifestFile.m_Flags
				, &RSyncID
				, [this, _FileName, _ManifestFile](TCAsyncResult<void> _Result) -> TCFuture<void>
				{
					auto &Internal = *mp_pInternal;
					if (_Result)
						co_await Internal.f_CommitFile(_FileName, _ManifestFile);

					co_return _Result;
				}
				, _ManifestFile.m_Digest
				, ProtocolVersion
			)
			.f_Wrap()
		;
		if (!Result)
			co_return Internal.fs_WriteError(Result.f_GetException(), _FileName);

		co_return fg_Move(*Result);
	}
}
