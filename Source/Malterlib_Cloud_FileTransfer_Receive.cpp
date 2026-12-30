// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>

#include <Mib/Compression/ZstandardAsync>
#include <Mib/Concurrency/ActorSequencerActor>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_FileTransfer.h"
#include "Malterlib_Cloud_FileTransfer_Internal.h"

namespace NMib::NCloud
{
	using namespace NCompression;
	using namespace NConcurrency;
	using namespace NContainer;
	using namespace NFile;
	using namespace NStorage;
	using namespace NStr;
	using namespace NTime;

	namespace
	{
		// The owner can release the destination as soon as the receiver shuts down. Track work on other actors so no write outlives the receiver.
		struct CBlockingJobs
		{
			umint m_nRunning = 0;
			TCVector<TCPromise<void>> m_OnDone;
			NAtomic::TCAtomic<bool> m_bCancelled = false; // Blocking actors check this flag before starting queued writes.
		};

		void fg_CheckCancelled(CBlockingJobs const &_Jobs)
		{
			if (_Jobs.m_bCancelled.f_Load())
				DMibError("The file transfer was aborted");
		}

		// Shutdown waits for deletion to finish. Check for cancellation during enumeration and between deletions to avoid waiting
		// for an entire directory tree. Cancellation can leave part of the tree in place.
		void fg_DeleteExisting(CStr const &_Path, CBlockingJobs const &_Jobs)
		{
			fg_CheckCancelled(_Jobs);

			auto Attributes = CFile::fs_GetAttributes(_Path);
			if (!(Attributes & EFileAttrib_Directory) || (Attributes & EFileAttrib_Link))
			{
				CFile::fs_DeleteFile(_Path);
				return;
			}

			CFile::CFindFilesOptions FindOptions(CFile::fs_AppendPath(_Path, "*"), false);
			FindOptions.m_AttribMask = EFileAttrib_File | EFileAttrib_Directory;
			FindOptions.m_fCheckAbort = [&_Jobs]
				{
					fg_CheckCancelled(_Jobs);
				}
			;

			for (auto &File : CFile::fs_FindFiles(FindOptions))
			{
				if ((File.m_Attribs & EFileAttrib_File) || (File.m_Attribs & EFileAttrib_Link))
				{
					fg_CheckCancelled(_Jobs);
					CFile::fs_DeleteFile(File.m_Path);
				}
				else if (File.m_Attribs & EFileAttrib_Directory)
					fg_DeleteExisting(File.m_Path, _Jobs);
			}

			fg_CheckCancelled(_Jobs);
			CFile::fs_DeleteDirectory(_Path);
		}

		struct CResumeFileInfo
		{
			~CResumeFileInfo();

			uint64 m_StartPosition = 0;
			NCryptography::CHashDigest_SHA256 m_StartDigest;
			CFile m_File;
		};

		CResumeFileInfo::~CResumeFileInfo()
		{
			if (!m_File.f_IsValid())
				return;

			auto BlockingActorCheckout = fg_BlockingActor();
			auto BlockingActor = BlockingActorCheckout.f_Actor();

			fg_Dispatch
				(
					BlockingActor
					, [File = fg_Move(m_File)]() mutable
					{
						File.f_Close();
					}
				)
				.f_OnResultSet(BlockingActorCheckout.f_MoveResultHandler("FileTransferReceive", "Error closing file"))
			;
		}

		template <typename tf_CReturn>
		TCFuture<tf_CReturn> fg_TrackBlockingJob(TCSharedPointer<CBlockingJobs> _pJobs, TCFuture<tf_CReturn> _Job)
		{
			auto Result = co_await fg_Move(_Job).f_Wrap();

			if (--_pJobs->m_nRunning == 0)
			{
				auto OnDone = fg_Move(_pJobs->m_OnDone);
				for (auto &Promise : OnDone)
					Promise.f_SetResult();
			}

			co_return fg_Move(Result);
		}

		// Count the job before the caller can suspend. The actor aborts suspended coroutines only after fp_Destroy returns,
		// so the tracking coroutine can still wake fp_Destroy.
		template <typename tf_CReturn>
		TCFuture<tf_CReturn> fg_BlockingJob(TCSharedPointer<CBlockingJobs> const &_pJobs, TCFuture<tf_CReturn> &&_Job)
		{
			++_pJobs->m_nRunning;
			return fg_TrackBlockingJob(_pJobs, fg_Move(_Job));
		}
	}

	struct CFileTransferReceive::CInternal : public CActorInternal
	{
		struct CFileCache
		{
			~CFileCache();

			CStr m_FileName;
			CFile m_File;
		};

		CStr m_BasePath;
		TCOptional<TCPromise<CFileTransferResult>> m_DonePromise;
		TCSharedPointer<CFileCache> m_pFileCache = fg_Construct();
		CSequencer m_WriteSequencer{"File transfer receive"};
		EFileAttrib m_AttributeMask = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UserExecute | EFileAttrib_UnixAttributesValid;
		EFileAttrib m_AttributeAdd = EFileAttrib_None;
		CStr m_RootDirectory;
		bool m_bCalled = false;
		bool m_bDoneCalled = false;
		bool m_bAbortByDestroy = false;
		bool m_bTransferDone = false;
		TCSharedPointer<CBlockingJobs> m_pBlockingJobs = fg_Construct();
		TCSharedPointer<CResumeFileInfo> m_pActiveFile;
	};

	CFileTransferReceive::CInternal::CFileCache::~CFileCache()
	{
		if (m_File.f_IsValid())
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			auto BlockingActor = BlockingActorCheckout.f_Actor();

			fg_Dispatch
				(
					BlockingActor
					, [File = fg_Move(m_File)]() mutable
					{
						File.f_Close();
					}
				)
				.f_OnResultSet(BlockingActorCheckout.f_MoveResultHandler("FileTransferReceive", "Error closing file"))
			;
		}
	}

	CFileTransferReceive::~CFileTransferReceive() = default;

	CFileTransferReceive::CFileTransferReceive(NStr::CStr const &_BasePath, EFileAttrib _AttributeMask, NFile::EFileAttrib _AttributeAdd)
		: mp_pInternal(fg_Construct())
	{
		auto &Internal = *mp_pInternal;
		Internal.m_AttributeMask = _AttributeMask;
		Internal.m_AttributeAdd = _AttributeAdd;
		Internal.m_BasePath = _BasePath;
	}

	TCFuture<void> CFileTransferReceive::fp_Destroy()
	{
		auto &Internal = *mp_pInternal;

		// Signal cancellation before waiting for the sequencer. A legacy write may already hold its turn while queued on a blocking actor.
		Internal.m_pBlockingJobs->m_bCancelled.f_Store(true);

		co_await fg_Move(Internal.m_WriteSequencer).f_Destroy().f_Wrap() > fg_LogError("FileTransferReceive", "Failed to destroy sequencer");

		co_await fp_EndBlockingJobs();

		co_return {};
	}

	// Cancel queued writes and wait for running jobs before closing either transfer protocol's files. An abort and shutdown can overlap,
	// so each caller must also wait for any close operation the other caller dispatches.
	TCFuture<void> CFileTransferReceive::fp_EndBlockingJobs()
	{
		auto &Internal = *mp_pInternal;
		auto pBlockingJobs = Internal.m_pBlockingJobs;

		pBlockingJobs->m_bCancelled.f_Store(true);

		while (true)
		{
			while (pBlockingJobs->m_nRunning)
				co_await pBlockingJobs->m_OnDone.f_Insert().f_Future();

			auto pActiveFile = fg_Move(Internal.m_pActiveFile);
			if (pActiveFile && !pActiveFile->m_File.f_IsValid())
				pActiveFile.f_Clear();

			CFile CacheFile = fg_Move(Internal.m_pFileCache->m_File);
			Internal.m_pFileCache->m_FileName.f_Clear();

			if (!pActiveFile && !CacheFile.f_IsValid())
				break;

			auto BlockingActorCheckout = fg_BlockingActor();
			co_await fg_BlockingJob<void>
				(
					pBlockingJobs
					, g_Dispatch(BlockingActorCheckout) / [pActiveFile, CacheFile = fg_Move(CacheFile)]() mutable
					{
						CFile File = fg_Move(CacheFile);
						if (File.f_IsValid())
							File.f_Close();

						if (pActiveFile)
							pActiveFile->m_File.f_Close();
					}
				)
				.f_Wrap()
				> fg_LogError("FileTransferReceive", "Failed to close the destination file")
			;
		}

		co_return {};
	}

	NConcurrency::TCFuture<CFileTransferContextDeprecated> CFileTransferReceive::f_ReceiveFilesDeprecated(uint64 _QueueSize, EReceiveFlag _Flags)
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		auto &Internal = *mp_pInternal;
		Internal.m_RootDirectory = Internal.m_BasePath;
		if (Internal.m_bCalled)
			co_return DMibErrorInstance("The file transfer context has already been gotten");
		Internal.m_bCalled = true;
		Internal.m_DonePromise = TCPromise<CFileTransferResult>();

		CFileTransferContextDeprecated::CInternal::CManifest Manifest;
		{
			auto BlockingActorCheckout = fg_BlockingActor();
			Manifest = co_await
				(
					fg_BlockingJob<CFileTransferContextDeprecated::CInternal::CManifest>
					(
						Internal.m_pBlockingJobs
						, g_Dispatch(BlockingActorCheckout) / [RootDirectory = Internal.m_RootDirectory, _Flags, pBlockingJobs = Internal.m_pBlockingJobs]
						() -> CFileTransferContextDeprecated::CInternal::CManifest
						{
							CFileTransferContextDeprecated::CInternal::CManifest Manifest;

							if (CFile::fs_FileExists(RootDirectory, EFileAttrib_File))
							{
								if (_Flags & EReceiveFlag_DeleteExisting)
								{
									fg_DeleteExisting(RootDirectory, *pBlockingJobs);
									return Manifest;
								}
								DMibError("Destination already exists but is a file");
							}

							if (!CFile::fs_FileExists(RootDirectory, EFileAttrib_Directory))
								return Manifest;

							if (_Flags & EReceiveFlag_DeleteExisting)
							{
								try
								{
									fg_DeleteExisting(RootDirectory, *pBlockingJobs);
								}
								catch (CExceptionFile const &)
								{
									if (!CFile::fs_FileExists(RootDirectory))
										return Manifest;
									throw;
								}

								return Manifest;
							}

							if (_Flags & EReceiveFlag_FailOnExisting)
								DMibError("Directory already exists");

							if (_Flags & EReceiveFlag_IgnoreExisting)
								return Manifest;

							{
								CFile::CFindFilesOptions FindOptions(RootDirectory + "/*", true);
								FindOptions.m_AttribMask = EFileAttrib_File;
								FindOptions.m_fCheckAbort = [pBlockingJobs]
									{
										fg_CheckCancelled(*pBlockingJobs);
									}
								;
								auto FoundFiles = CFile::fs_FindFiles(FindOptions);
								for (auto &File : FoundFiles)
								{
									fg_CheckCancelled(*pBlockingJobs);
									CStr RelativePath = File.m_Path.f_Extract(RootDirectory.f_GetLen() + 1);
									auto &OutFile = Manifest.m_Files[RelativePath];
									OutFile.m_FileSize = CFile::fs_GetFileSize(File.m_Path);
								}
							}
							return Manifest;
						}
					)
					% "Failed to generate current manifest"
				)
			;
		}
		CFileTransferContextDeprecated StartDownloadResult;
		CFileTransferContextDeprecated::CInternal &StartDownload = *(StartDownloadResult.mp_pInternal);
		StartDownload.m_Manifest = fg_Move(Manifest);
		StartDownload.m_QueueSize = _QueueSize;
		StartDownload.m_DispatchActor = fg_ThisActor(this);

		StartDownload.m_fStateChange = [this, AllowDestroy = g_AllowWrongThreadDestroy]
			(CFileTransferContextDeprecated::CInternal::CStateChange _StateChange) mutable -> NConcurrency::TCFuture<CFileTransferContextDeprecated::CInternal::CStateChange::CResult>
			{
				CFileTransferContextDeprecated::CInternal::CStateChange::CResult Result = _StateChange.f_GetResult();
				auto &Internal = *mp_pInternal;

				if (Internal.m_DonePromise->f_IsSet())
					co_return fg_Move(Result);

				if (_StateChange.m_State == CFileTransferContextDeprecated::CInternal::EState_Error)
					Internal.m_DonePromise->f_SetException(DMibErrorInstance(_StateChange.m_Error));
				else if (_StateChange.m_State == CFileTransferContextDeprecated::CInternal::EState_Finished)
				{
					// Older senders can report completion before the receiver acknowledges an empty file. Wait for earlier writes to finish
					// because the owner can destroy the receiver and cancel queued writes as soon as we report success.
					auto WritesDone = co_await Internal.m_WriteSequencer.f_Sequence().f_Wrap();
					if (Internal.m_DonePromise->f_IsSet())
						co_return fg_Move(Result);

					if (!WritesDone)
						Internal.m_DonePromise->f_SetException(WritesDone.f_GetException());
					else
						Internal.m_DonePromise->f_SetResult(_StateChange.m_Finished);
				}

				co_return fg_Move(Result);
			}
		;

		StartDownload.m_fSendPart = [this, AllowDestroy = g_AllowWrongThreadDestroy]
			(CFileTransferContextDeprecated::CInternal::CSendPart _Part) mutable -> NConcurrency::TCFuture<CFileTransferContextDeprecated::CInternal::CSendPart::CResult>
			{
				auto &Internal = *mp_pInternal;
				auto SequenceSubscription = co_await Internal.m_WriteSequencer.f_Sequence();
				if (Internal.m_pBlockingJobs->m_bCancelled.f_Load())
					co_return DMibErrorInstance("The file transfer was aborted");

				auto BlockingActorCheckout = fg_BlockingActor();
				auto Result = co_await fg_BlockingJob<CFileTransferContextDeprecated::CInternal::CSendPart::CResult>
					(
						Internal.m_pBlockingJobs
						, g_Dispatch(BlockingActorCheckout) /
						[
							pCache = Internal.m_pFileCache
							, pBlockingJobs = Internal.m_pBlockingJobs
							, RootDirectory = Internal.m_RootDirectory
							, DownloadPart = fg_Move(_Part)
							, AttributeMask = Internal.m_AttributeMask
							, AttributeAdd = Internal.m_AttributeAdd
						]
						() mutable -> CFileTransferContextDeprecated::CInternal::CSendPart::CResult
						{
							fg_CheckCancelled(*pBlockingJobs);

							CStr Error;
							if (!NFile::CFile::fs_IsSafeRelativePath(DownloadPart.m_FilePath, Error))
								DMibError(fg_Format("File path cannot {}", Error));

							CStr FilePath = fg_Format("{}/{}", RootDirectory, DownloadPart.m_FilePath);

							auto &Cache = *pCache;

							auto Attributes = DownloadPart.m_FileAttributes;

							if (Attributes == EFileAttrib_None)
								Attributes = EFileAttrib_UserWrite | EFileAttrib_UserRead | EFileAttrib_UnixAttributesValid;

							Attributes = ((Attributes & AttributeMask) | AttributeAdd);

							if (Cache.m_FileName != FilePath)
							{
								CFile::fs_CreateDirectory(CFile::fs_GetPath(FilePath));
								Cache.m_File.f_Open
									(
										FilePath
										, EFileOpen_Write | EFileOpen_DontTruncate | EFileOpen_ShareAll
										, Attributes | EFileAttrib_UserWrite | EFileAttrib_UserRead | EFileAttrib_UnixAttributesValid
									)
								;
							}

							Cache.m_File.f_SetPosition(DownloadPart.m_FilePosition);
							Cache.m_File.f_Write(DownloadPart.m_Data.f_GetArray(), DownloadPart.m_Data.f_GetLen());

							if (DownloadPart.m_bFinished)
							{
								Cache.m_File.f_SetLength(DownloadPart.m_FilePosition + DownloadPart.m_Data.f_GetLen());
								Cache.m_File.f_SetAttributes(Attributes);
								Cache.m_File.f_SetWriteTime(DownloadPart.m_WriteTime);
								Cache.m_FileName.f_Clear();
								Cache.m_File.f_Close();
							}

							return DownloadPart.f_GetResult();
						}
					)
				;
				co_return fg_Move(Result);
			}
		;

		co_return fg_Move(StartDownloadResult);
	}

	auto CFileTransferReceive::f_ReceiveFiles(NConcurrency::TCAsyncGenerator<CFileTransferSendDownloadFile> _FilesGenerator, uint64 _QueueSize, EReceiveFlag _Flags)
		-> NConcurrency::TCFuture<CFileTransferResult>
	{
		auto CheckDestroy = co_await f_CheckDestroyedOnResume();

		auto &Internal = *mp_pInternal;
		Internal.m_RootDirectory = Internal.m_BasePath;

		if (Internal.m_bCalled)
			co_return DMibErrorInstance("Receive files was already called previously");

		Internal.m_bCalled = true;
		Internal.m_bAbortByDestroy = true;

		auto CheckAborted = co_await fg_OnResume
			(
				[pBlockingJobs = Internal.m_pBlockingJobs]() -> NException::CExceptionPointer
				{
					if (pBlockingJobs->m_bCancelled.f_Load())
						return DMibErrorInstance("The file transfer was aborted");

					return {};
				}
			)
		;

		{
			auto BlockingActorCheckout = fg_BlockingActor();
			co_await
				(
					fg_BlockingJob<void>
					(
						Internal.m_pBlockingJobs
						, g_Dispatch(BlockingActorCheckout) / [RootDirectory = Internal.m_RootDirectory, _Flags, pBlockingJobs = Internal.m_pBlockingJobs]() -> TCFuture<void>
						{
							auto CaptureScope = co_await g_CaptureExceptions;

							if (CFile::fs_FileExists(RootDirectory, EFileAttrib_File))
							{
								if (_Flags & EReceiveFlag_DeleteExisting)
								{
									fg_DeleteExisting(RootDirectory, *pBlockingJobs);
									co_return {};
								}
								co_return DMibErrorInstance("Destination already exists but is a file");
							}

							if (!CFile::fs_FileExists(RootDirectory, EFileAttrib_Directory))
								co_return {};

							if (_Flags & EReceiveFlag_DeleteExisting)
							{
								try
								{
									fg_DeleteExisting(RootDirectory, *pBlockingJobs);
								}
								catch (CExceptionFile const &)
								{
									if (!CFile::fs_FileExists(RootDirectory))
										co_return {};

									co_return NException::fg_CurrentException();
								}

								co_return {};
							}

							if (_Flags & EReceiveFlag_FailOnExisting)
								co_return DMibErrorInstance("Directory already exists");

							co_return {};
						}
					)
					% ("Failed to generate current manifest: {}"_f << Internal.m_RootDirectory)
				)
			;
		}

		auto DownloadPipelineLength = _QueueSize / gc_IdealIoSize;

		CFileTransferResult Result;
		CStopwatch Stopwatch{true};

		auto iFile = co_await (fg_Move(_FilesGenerator).f_GetPipelinedIterator() % "GetPipelined File");
		auto DestroyIterator = co_await NConcurrency::fg_AsyncDestroy(iFile);

		CActorSubscription LastSubscriptions;

		for (; iFile; co_await (++iFile % "Next File"))
		{
			auto &&RemoteFile = *iFile;

			CStr Error;
			if (!NFile::CFile::fs_IsSafeRelativePath(RemoteFile.m_FilePath, Error))
				co_return DMibErrorInstance("File path cannot {}"_f << Error);

			if (RemoteFile.m_FilePath.f_IsEmpty() && (RemoteFile.m_FileAttributes & EFileAttrib_Link))
				co_return DMibErrorInstance("An incoming link cannot replace the transfer root");

			CStr FilePath = Internal.m_RootDirectory / RemoteFile.m_FilePath;

			auto Attributes = RemoteFile.m_FileAttributes;

			if (Attributes == EFileAttrib_None)
				Attributes = EFileAttrib_UserWrite | EFileAttrib_UserRead | EFileAttrib_UnixAttributesValid;

			Attributes = ((Attributes & Internal.m_AttributeMask) | Internal.m_AttributeAdd);

			TCSharedPointer<CResumeFileInfo> pResumeFileInfo = fg_Construct();
			Internal.m_pActiveFile = pResumeFileInfo;
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						fg_BlockingJob<void>
						(
							Internal.m_pBlockingJobs
							, g_Dispatch(BlockingActorCheckout) /
							[
								pResumeFileInfo
								, pBlockingJobs = Internal.m_pBlockingJobs
								, FilePath
								, RootDirectory = Internal.m_RootDirectory
								, RelativePath = RemoteFile.m_FilePath
								, _Flags
								, ExpectedLen = RemoteFile.m_FileSize
								, Attributes
								, SymlinkContents = RemoteFile.m_SymlinkContents
								, WriteTime = RemoteFile.m_WriteTime
								, FileAttributes = RemoteFile.m_FileAttributes
							]
							() -> TCFuture<void>
							{
								auto CaptureScope = co_await g_CaptureExceptions;

								fg_CheckCancelled(*pBlockingJobs);

								// A file or link can replace a link at its own path. A directory would follow it.
								bool bReplacesLink = (FileAttributes & EFileAttrib_Link) || (FileAttributes & (EFileAttrib_File | EFileAttrib_Directory)) == EFileAttrib_File;
								for (CStr Path = bReplacesLink ? CFile::fs_GetPath(RelativePath) : RelativePath; !Path.f_IsEmpty(); Path = CFile::fs_GetPath(Path))
								{
									if (CFile::fs_FileExists(RootDirectory / Path, EFileAttrib_Link))
										co_return DMibErrorInstance("Cannot receive '{}' through link '{}'"_f << RelativePath << Path);
								}

								CFile::fs_CreateDirectory(CFile::fs_GetPath(FilePath));

								if (FileAttributes & EFileAttrib_Link)
								{
									if (CFile::fs_FileExists(FilePath, EFileAttrib_Link))
									{
										auto CurrentContents = CFile::fs_ResolveSymbolicLink(FilePath);
										if (CurrentContents == SymlinkContents)
										{
											CFile::fs_SetAttributesOnLink(FilePath, Attributes);
											CFile::fs_SetWriteTimeOnLink(FilePath, WriteTime);

											co_return {};
										}

										CFile::fs_DeleteFile(FilePath);
									}
									else if (CFile::fs_FileExists(FilePath, EFileAttrib_File))
										CFile::fs_DeleteFile(FilePath);

									CFile::fs_CreateDirectory(CFile::fs_GetPath(FilePath));
									CFile::fs_CreateSymbolicLink(SymlinkContents, FilePath, FileAttributes, ESymbolicLinkFlag_Relative);
									CFile::fs_SetAttributesOnLink(FilePath, Attributes);
									CFile::fs_SetWriteTimeOnLink(FilePath, WriteTime);

									co_return {};
								}
								else if (FileAttributes & EFileAttrib_Directory)
								{
									CFile::fs_CreateDirectory(FilePath);
									CFile::fs_SetAttributes(FilePath, Attributes | EFileAttrib_UserExecute | EFileAttrib_UnixAttributesValid);
									CFile::fs_SetWriteTime(FilePath, WriteTime);

									co_return {};
								}
								else if (FileAttributes & EFileAttrib_File)
								{
									if (CFile::fs_FileExists(FilePath, EFileAttrib_Link))
										CFile::fs_DeleteFile(FilePath);
									else if (CFile::fs_FileExists(FilePath, EFileAttrib_Directory))
										fg_DeleteExisting(FilePath, *pBlockingJobs);

									fg_CheckCancelled(*pBlockingJobs);
								}

								auto OpenAttributes = Attributes | EFileAttrib_UserWrite | EFileAttrib_UserRead | EFileAttrib_UnixAttributesValid;

								if ((_Flags & EReceiveFlag_IgnoreExisting) || ExpectedLen == TCLimitsInt<uint64>::mc_Max)
								{
									pResumeFileInfo->m_File.f_Open(FilePath, EFileOpen_Write | EFileOpen_ShareAll | EFileOpen_NoLocalCache, OpenAttributes);
									co_return {};
								}

								auto &File = pResumeFileInfo->m_File;
								File.f_Open(FilePath, EFileOpen_Read | EFileOpen_Write | EFileOpen_DontTruncate | EFileOpen_ShareAll | EFileOpen_NoLocalCache, OpenAttributes);

								uint64 CurrentLength = File.f_GetLength();
								uint64 ResumeLength;
								if (CurrentLength == ExpectedLen)
									ResumeLength = ExpectedLen;
								else
									ResumeLength = (fg_Min(CurrentLength, ExpectedLen) / gc_IdealIoSize) * gc_IdealIoSize;

								pResumeFileInfo->m_StartDigest = CFile::fs_GetFileChecksum_SHA256(File, ResumeLength);
								pResumeFileInfo->m_StartPosition = ResumeLength;

								co_return {};
							}
						)
						% "Failed to generate resume file info"
					)
				;
			}

			if ((RemoteFile.m_FileAttributes & EFileAttrib_Link) || !(RemoteFile.m_FileAttributes & EFileAttrib_File))
				continue;

			auto DownloadContents = co_await (RemoteFile.m_fGetDataGenerator(pResumeFileInfo->m_StartPosition, pResumeFileInfo->m_StartDigest) % "Get Data Generator");

			uint64 FilePosition = fg_Min(DownloadContents.m_StartPosition, pResumeFileInfo->m_StartPosition);

			TCFutureVector<void> Writes;

			CRoundRobinBlockingActors BlockingActors(4);

			auto DataGenerator = fg_Move(DownloadContents.m_DataGenerator);
			if (_Flags & EReceiveFlag_DecompressZstandard)
				DataGenerator = fg_DecompressZstandardAsync(fg_Move(DataGenerator));

			{
				CPriorityScope LowPriority(CPriorityScope::mc_PriorityLow);
				for (auto iData = co_await (fg_Move(DataGenerator).f_GetPipelinedIterator(DownloadPipelineLength) % "GetPipelined Data"); iData; co_await (++iData % "Next Data"))
				{
					auto &&Data = *iData;
					auto DataLen = Data.f_GetLen();
					fg_BlockingJob<void>
						(
							Internal.m_pBlockingJobs
							, g_Dispatch(*BlockingActors) / [pResumeFileInfo, pBlockingJobs = Internal.m_pBlockingJobs, FilePosition, Data = fg_Move(Data)]() mutable
							{
								if (pBlockingJobs->m_bCancelled.f_Load())
									return;

								auto &File = pResumeFileInfo->m_File;
								File.f_WriteNoLocalCache(FilePosition, Data.f_GetArray(), Data.f_GetLen());
							}
						)
						> Writes
					;

					FilePosition += DataLen;
					Result.m_nBytes += DataLen;
				}
			}

			co_await (fg_AllDone(Writes) % "Writing output data failed");

			if (RemoteFile.m_FileSize != TCLimitsInt<uint64>::mc_Max && !(_Flags & EReceiveFlag_DecompressZstandard) && FilePosition != RemoteFile.m_FileSize)
				co_return DMibErrorInstance("Number of transferred bytes does not match expected file size");

			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await fg_BlockingJob<void>
					(
						Internal.m_pBlockingJobs
						, g_Dispatch(BlockingActorCheckout) / [pResumeFileInfo, pBlockingJobs = Internal.m_pBlockingJobs, Attributes, WriteTime = RemoteFile.m_WriteTime, FilePosition]
						() mutable
						{
							// If this check sees cancellation, leave the file for fp_EndBlockingJobs to close. Once finalization has started, shutdown waits for it.
							fg_CheckCancelled(*pBlockingJobs);

							auto &File = pResumeFileInfo->m_File;
							File.f_SetLength(FilePosition);
							File.f_SetAttributes(Attributes);
							File.f_SetWriteTime(WriteTime);
							File.f_Close();
						}
					)
				;
			}

			LastSubscriptions = fg_Move(DownloadContents.m_Subscription);
		}

		Internal.m_bTransferDone = true;

		if (LastSubscriptions)
			co_await fg_Exchange(LastSubscriptions, nullptr)->f_Destroy();

		Result.m_nSeconds = Stopwatch.f_GetTime();

		co_return Result;
	}

	NConcurrency::TCFuture<CFileTransferResult> CFileTransferReceive::f_GetResultDeprecated()
	{
		auto &Internal = *mp_pInternal;

		if (Internal.m_bDoneCalled)
			co_return DMibErrorInstance("The file result has already been gotten");

		Internal.m_bDoneCalled = true;

		co_return co_await Internal.m_DonePromise->f_Future();
	}

	NConcurrency::TCFuture<NConcurrency::CActorSubscription> CFileTransferReceive::f_GetAbortSubscription()
	{
		co_return g_ActorSubscription / [this]() -> TCFuture<void>
			{
				auto &Internal = *mp_pInternal;
				if (Internal.m_bAbortByDestroy)
				{
					if (!Internal.m_bTransferDone)
					{
						// A second request to destroy this actor returns immediately. Wait for writes here so the owner can release the destination safely.
						co_await fp_EndBlockingJobs();

						auto Error = co_await fg_ThisActor(this).f_Destroy().f_Wrap();
						if (!Error.f_HasExceptionType<CExceptionActorAlreadyDestroyed>())
							Error > fg_LogError("FileTransferReceive", "Failed to destroy file transfer when aborting");
					}

					co_return {};
				}

				if (Internal.m_DonePromise)
				{
					if (Internal.m_DonePromise->f_IsSet())
						co_return {};

					Internal.m_DonePromise->f_SetException(DMibErrorInstance("Remote disconnected or aborted"));
				}

				co_return {};
			}
		;
	}
}
