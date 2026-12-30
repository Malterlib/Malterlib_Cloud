// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/Hashes/SHA>
#include <Mib/Concurrency/DistributedActor>
#include <Mib/Cloud/BackupManager>
#include <Mib/File/RSync>
#include <Mib/Test/Exception>

using namespace NMib;
using namespace NMib::NConcurrency;
using namespace NMib::NFile;
using namespace NMib::NStr;
using namespace NMib::NContainer;
using namespace NMib::NCloud;
using namespace NMib::NStorage;
using namespace NMib::NTime;
using namespace NMib::NTest;
using namespace NMib::NCryptography;
using namespace NMib::NFunction;

// BackupManager headers rely on the using directives above for unqualified type names.
#include "../Apps/BackupManager/Source/Malterlib_Cloud_App_BackupManager_BackupInstance.h"

using namespace NMib::NCloud::NBackupManager;

namespace
{
	fp64 g_Timeout = 60.0 * gc_TimeoutMultiplier;

	struct CRSyncSender
	{
		TCBinaryStreamFile<> m_File;
		TCUniquePointer<CRSyncServer> m_pServer;
		TCPromise<void> m_HoldReached;
		TCPromise<void> m_TransferEnded;
		TCOptional<TCPromise<CIOByteVector>> m_HeldPacket;
		TCVector<TCPromise<CIOByteVector>> m_HeldPackets;
		umint m_iHoldPacket = 0; // Set this to a one-based packet number to hold just that packet, or zero to disable this option.
		umint m_nPackets = 0;
		bool m_bHoldAfterFirstData = false;
		bool m_bDataSent = false;

		umint m_nSwapPackets = 0; // The replies to this many packets after the first are delivered in pairs, the later one first.
	};

	struct CBackupManagerServerRSync_Tests : public NMib::NTest::CTest
	{
		void f_DoTests();
	};

	void CBackupManagerServerRSync_Tests::f_DoTests()
	{
		DMibTestSuite("Commit") -> TCFuture<void>
		{
			CStr RootDirectory = CFile::fs_GetProgramDirectory() / "BackupManagerServerRSync";
			fg_TestAddCleanupPath(RootDirectory);

			if (CFile::fs_FileExists(RootDirectory))
				CFile::fs_DeleteDirectoryRecursive(RootDirectory);

			CFile::fs_CreateDirectory(RootDirectory);

			CStr SourcePath = RootDirectory / "Source.bin";
			{
				CByteVector Data;
				Data.f_SetLen(20 * 1024 * 1024);
				for (umint iByte = 0; iByte < Data.f_GetLen(); ++iByte)
					Data[iByte] = uint8((iByte * 2654435761u) >> 13);
				CFile::fs_WriteFile(Data, SourcePath);
			}

			// f_StartRSync reads the protocol version from the calling host.
			CCallingHostInfoScope CallingHost
				(
					CCallingHostInfo({}, {}, "Unique host", CHostInfo("Real host", "Friendly name"), "Execution", EBackupManagerProtocolVersion_Current, "", "", nullptr, 128)
				)
			;

			TCActor<CBackupInstance> BackupInstance = fg_ConstructActor<CBackupInstance>
				(
					fg_Construct("Backup instance test")
					, "Test"
					, CTime::fs_NowUTC()
					, "TestID"
					, RootDirectory
					, false
					, TCActor<CBackupSource>{}
				)
			;
			auto DestroyBackupInstance = co_await fg_AsyncDestroy(BackupInstance);

			CStr StagingDirectory = RootDirectory / "Backups/Test/Sync_TestID/RSyncStaging";
			auto fStagingFiles = [StagingDirectory]()
				{
					return CFile::fs_FindFiles(StagingDirectory / "*");
				}
			;

			// On Windows the directory entry can lag behind writes through an open handle. Query the file handle for the current length.
			auto fStagingFileLength = [](CStr const &_Path) -> uint64
				{
					CFile File;
					File.f_Open(_Path, EFileOpen_ReadAttribs | EFileOpen_ShareAll);
					return File.f_GetLength();
				}
			;

			auto fStartRSyncOn = [&]
				(
					TCActor<CBackupInstance> const &_BackupInstance
					, CStr const &_FileName
					, CStr const &_SourcePath
					, TCSharedPointer<CRSyncSender> const &_pSender
					, EDirectoryManifestSyncFlag _SyncFlags = EDirectoryManifestSyncFlag_None
				)
				-> TCFuture<TCActorSubscriptionWithID<>>
				{
					_pSender->m_File.f_Open(_SourcePath, EFileOpen_Read | EFileOpen_ShareAll);
					_pSender->m_pServer = fg_Construct(_pSender->m_File, 8 * 1024 * 1024, ERSyncFlag_UseSHA256);

					CBackupManagerBackup::CManifestFile ManifestFile;
					ManifestFile.m_Attributes = EFileAttrib_File;
					ManifestFile.m_OriginalPath = _FileName;
					ManifestFile.m_Flags = _SyncFlags;
					ManifestFile.m_Length = CFile::fs_GetFileSize(_SourcePath);
					ManifestFile.m_Digest = CFile::fs_GetFileChecksum_SHA256(_SourcePath);

					return _BackupInstance
						(
							&CBackupInstance::f_StartRSync
							, _FileName
							, ManifestFile
							, g_ActorFunctor
							(
								g_ActorSubscription / [_pSender]
								{
									if (!_pSender->m_HoldReached.f_IsSet() && (_pSender->m_iHoldPacket || _pSender->m_bHoldAfterFirstData))
										_pSender->m_HoldReached.f_SetException(DMibErrorInstance("The transfer ended before the sender held a packet"));

									if (!_pSender->m_TransferEnded.f_IsSet())
										_pSender->m_TransferEnded.f_SetResult();
								}
							)
							/ [_pSender](CIOByteVector _Packet) -> TCFuture<CIOByteVector>
							{
								auto CaptureScope = co_await g_CaptureExceptions;

								++_pSender->m_nPackets;

								if (!_pSender->m_HoldReached.f_IsSet() && _pSender->m_nPackets == _pSender->m_iHoldPacket)
								{
									_pSender->m_HoldReached.f_SetResult();
									TCPromiseFuturePair<CIOByteVector> Held;
									_pSender->m_HeldPacket = fg_Move(Held.m_Promise);
									co_return co_await fg_Move(Held.m_Future);
								}

								CIOByteVector ToSend;
								_pSender->m_pServer->f_ProcessPacket
									(
										_Packet
										, ToSend
										, []
										{
										}
									)
								;

								if (_pSender->m_nPackets > 1 && _pSender->m_nPackets <= _pSender->m_nSwapPackets + 1)
								{
									if (_pSender->m_HeldPackets.f_IsEmpty())
									{
										TCPromiseFuturePair<CIOByteVector> Held;
										_pSender->m_HeldPackets.f_Insert(fg_Move(Held.m_Promise));
										co_await fg_Move(Held.m_Future);
										co_return fg_Move(ToSend);
									}

									// The call runs after this reply has been sent.
									(
										g_Dispatch(fg_CurrentActor()) / [Held = _pSender->m_HeldPackets.f_PopBack()]
										{
											Held.f_SetResult(CIOByteVector{});
										}
									)
									.f_DiscardResult();

									co_return fg_Move(ToSend);
								}

								// Use the first reply of at least 1 MiB as the cutoff. When the destination exists, the reply carries source
								// checksums that let the receiver reuse matching data from the destination. The test can release the next reply to let some data reach the staging file.
								if (_pSender->m_bHoldAfterFirstData)
								{
									if (_pSender->m_bDataSent)
									{
										if (!_pSender->m_HoldReached.f_IsSet())
											_pSender->m_HoldReached.f_SetResult();

										TCPromiseFuturePair<CIOByteVector> Held;
										_pSender->m_HeldPackets.f_Insert(fg_Move(Held.m_Promise));
										co_await fg_Move(Held.m_Future);
										co_return fg_Move(ToSend);
									}

									if (ToSend.f_GetLen() >= 1024 * 1024)
										_pSender->m_bDataSent = true;
								}

								co_return fg_Move(ToSend);
							}
						)
					;
				}
			;

			auto fStartRSyncFrom = [&](CStr const &_FileName, CStr const &_SourcePath, TCSharedPointer<CRSyncSender> const &_pSender) -> TCFuture<TCActorSubscriptionWithID<>>
				{
					return fStartRSyncOn(BackupInstance, _FileName, _SourcePath, _pSender);
				}
			;

			auto fStartRSync = [&](CStr const &_FileName, TCSharedPointer<CRSyncSender> const &_pSender) -> TCFuture<TCActorSubscriptionWithID<>>
				{
					return fStartRSyncFrom(_FileName, SourcePath, _pSender);
				}
			;

			{
				DMibTestPath("Completed Transfer");

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				auto Subscription = co_await fStartRSync("Completed.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectTrue(DestroyResult);

				CStr Committed = RootDirectory / "Backups/Test/Sync_TestID/Files/Completed.bin";
				DMibExpectTrue(CFile::fs_ReadFile(Committed) == CFile::fs_ReadFile(SourcePath));
			}

			{
				DMibTestPath("Replies In Another Order");

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_nSwapPackets = 10; // The source needs 20 packets of 1 MiB.
				auto Subscription = co_await fStartRSync("Swapped.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectTrue(DestroyResult);
				DMibExpect(pSender->m_nPackets, >, 11);
				DMibExpectTrue(CFile::fs_ReadFile(RootDirectory / "Backups/Test/Sync_TestID/Files/Swapped.bin") == CFile::fs_ReadFile(SourcePath));
			}

			{
				DMibTestPath("Ended Transfer");

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_iHoldPacket = 1;
				auto Subscription = co_await fStartRSync("Ended.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_HoldReached.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the first rsync packet");

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectFalse(DestroyResult);
				DMibExpectException(DestroyResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("RSync ended before the transfer completed"));

				if (pSender->m_HeldPacket)
					pSender->m_HeldPacket->f_SetException(DMibErrorInstance("Test ended the transfer"));
			}

			{
				DMibTestPath("Ended Transfer Keeps The Last Good Backup");

				CByteVector Previous;
				Previous.f_SetLen(512 * 1024);
				for (umint iByte = 0; iByte < Previous.f_GetLen(); ++iByte)
					Previous[iByte] = uint8((iByte * 40503u) >> 7);

				CStr LatestPath = RootDirectory / "Backups/Test/Latest/Kept.bin";
				CStr CurrentPath = RootDirectory / "Backups/Test/Sync_TestID/Files/Kept.bin";
				CFile::fs_CreateDirectory(CFile::fs_GetPath(LatestPath));
				CFile::fs_CreateDirectory(CFile::fs_GetPath(CurrentPath));
				CFile::fs_WriteFile(Previous, LatestPath);
				CFile::fs_CreateHardLink(LatestPath, CurrentPath);

				auto fStagedLength = [fStagingFiles, fStagingFileLength]() -> uint64
					{
						uint64 Length = 0;
						for (auto &StagingFile : fStagingFiles())
							Length += fStagingFileLength(StagingFile);

						return Length;
					}
				;

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_bHoldAfterFirstData = true;

				auto fReleaseHeldPackets = [pSender]
					{
						pSender->m_bHoldAfterFirstData = false;
						auto HeldPackets = fg_Move(pSender->m_HeldPackets);
						for (auto &HeldPacket : HeldPackets)
							HeldPacket.f_SetException(DMibErrorInstance("Test ended the transfer"));
					}
				;

				auto ReleaseHeldPackets = g_OnScopeExit / [fReleaseHeldPackets]
					{
						fReleaseHeldPackets();
					}
				;

				auto Subscription = co_await fStartRSync("Kept.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_HoldReached.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to request data");

				DMibAssertFalse(pSender->m_HeldPackets.f_IsEmpty());
				pSender->m_HeldPackets.f_GetFirst().f_SetResult(CIOByteVector{});
				pSender->m_HeldPackets.f_Remove(0);

				CStopwatch Stopwatch{true};
				while (fStagedLength() == 0)
				{
					if (Stopwatch.f_GetTime() > g_Timeout)
						co_return DMibErrorInstance("Timed out waiting for the rsync to write to its staging file");

					co_await fg_Timeout(0.01);
				}

				DMibExpect(fStagedLength(), <, CFile::fs_GetFileSize(SourcePath));

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectFalse(DestroyResult);
				DMibExpectException(DestroyResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("RSync ended before the transfer completed"));

				fReleaseHeldPackets();

				DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == Previous);
				DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == Previous);
				// On Windows the pattern Kept.bin.* can also match Kept.bin. Check that the original name is the only one with this prefix.
				TCVector<CStr> KeptFiles;
				for (auto &File : CFile::fs_FindFiles(CFile::fs_GetPath(CurrentPath) / "*"))
				{
					if (CFile::fs_GetFile(File).f_StartsWith("Kept.bin"))
						KeptFiles.f_Insert(File);
				}

				DMibExpect(KeptFiles, ==, TCVector<CStr>{CurrentPath});
				DMibExpect(fStagingFiles().f_GetLen(), ==, 0);

				{
					DMibTestPath("Completed");

					TCSharedPointer<CRSyncSender> pCompletedSender = fg_Construct();
					auto CompletedSubscription = co_await fStartRSync("Kept.bin", pCompletedSender).f_Timeout(g_Timeout, "Timed out starting rsync");
					co_await pCompletedSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");

					auto CompletedResult = co_await CompletedSubscription->f_Destroy().f_Wrap();
					DMibExpectTrue(CompletedResult);

					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == CFile::fs_ReadFile(SourcePath));
					DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == Previous);
				}
			}

			{
				DMibTestPath("Rsync Deletes An Abandoned Staging File");

				CStr ResumedDirectory = RootDirectory / "Backups/Test/Sync_ResumedID";
				CStr CurrentPath = ResumedDirectory / "Files/Abandoned.bin";
				CStr AbandonedPath = ResumedDirectory / "RSyncStaging/ABCDEFGHJKLMNPQRS.rsync";
				CStr BackupFilePath = CurrentPath + ".daily.rsync";
				CStr BackupFileLikeStagingPath = ResumedDirectory / "Files/ABCDEFGHJKLMNPQRS.rsync";
				CFile::fs_CreateDirectory(CFile::fs_GetPath(CurrentPath));
				CFile::fs_CreateDirectory(CFile::fs_GetPath(AbandonedPath));
				CFile::fs_WriteStringToFile(AbandonedPath, "Partial data");
				CFile::fs_WriteStringToFile(BackupFilePath, "Backup file");
				CFile::fs_WriteStringToFile(BackupFileLikeStagingPath, "Backup file like staging");

				TCActor<CBackupInstance> ResumedInstance = fg_ConstructActor<CBackupInstance>
					(
						fg_Construct("Resumed backup instance test")
						, "Test"
						, CTime::fs_NowUTC()
						, "ResumedID"
						, RootDirectory
						, false
						, TCActor<CBackupSource>{}
					)
				;
				auto DestroyResumedInstance = co_await fg_AsyncDestroy(ResumedInstance);

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				auto Subscription = co_await fStartRSyncOn(ResumedInstance, "Abandoned.bin", SourcePath, pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectTrue(DestroyResult);

				DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == CFile::fs_ReadFile(SourcePath));
				DMibExpectFalse(CFile::fs_FileExists(AbandonedPath));
				DMibExpect(CFile::fs_FindFiles(ResumedDirectory / "RSyncStaging/*").f_GetLen(), ==, 0);
				DMibExpect(CFile::fs_ReadStringFromFile(BackupFilePath), ==, "Backup file");
				DMibExpect(CFile::fs_ReadStringFromFile(BackupFileLikeStagingPath), ==, "Backup file like staging");
			}

			{
				DMibTestPath("Failed Packet Deletes The Staging File");

				CStr CurrentPath = RootDirectory / "Backups/Test/Sync_TestID/Files/Failed.bin";
				auto fStagedFiles = fStagingFiles;

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_bHoldAfterFirstData = true;

				auto ReleaseHeldPackets = g_OnScopeExit / [pSender]
					{
						pSender->m_bHoldAfterFirstData = false;
						auto HeldPackets = fg_Move(pSender->m_HeldPackets);
						for (auto &HeldPacket : HeldPackets)
							HeldPacket.f_SetException(DMibErrorInstance("Test ended the transfer"));
					}
				;

				auto Subscription = co_await fStartRSync("Failed.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_HoldReached.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to request more data");

				auto fStaged = [fStagedFiles, fStagingFileLength]
					{
						for (auto &StagedFile : fStagedFiles())
						{
							if (fStagingFileLength(StagedFile) > 0)
								return true;
						}

						return false;
					}
				;

				CStopwatch Stopwatch{true};
				while (!fStaged())
				{
					if (Stopwatch.f_GetTime() > g_Timeout)
						co_return DMibErrorInstance("Timed out waiting for the rsync to write to its staging file");

					co_await fg_Timeout(0.01);
				}

				// Requests already in flight can arrive after the test fails the held replies. Let those requests finish.
				pSender->m_bHoldAfterFirstData = false;
				auto HeldPackets = fg_Move(pSender->m_HeldPackets);
				for (auto &HeldPacket : HeldPackets)
					HeldPacket.f_SetException(DMibErrorInstance("Source file was truncated"));

				while (!fStagedFiles().f_IsEmpty())
				{
					if (Stopwatch.f_GetTime() > g_Timeout)
						co_return DMibErrorInstance("Timed out waiting for BackupManager to delete the staging file after rsync failed");

					co_await fg_Timeout(0.01);
				}

				DMibExpect(fStagedFiles().f_GetLen(), ==, 0);
				DMibExpectFalse(CFile::fs_FileExists(CurrentPath));

				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectFalse(DestroyResult);
				DMibExpectException(DestroyResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("General failure for RSync"));
			}

			{
				DMibTestPath("Destroyed Instance Deletes The Staging File");

				TCActor<CBackupInstance> DestroyedInstance = fg_ConstructActor<CBackupInstance>
					(
						fg_Construct("Destroyed backup instance test")
						, "Test"
						, CTime::fs_NowUTC()
						, "DestroyedID"
						, RootDirectory
						, false
						, TCActor<CBackupSource>{}
					)
				;

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_iHoldPacket = 1;
				auto Subscription = co_await fStartRSyncOn(DestroyedInstance, "Destroyed.bin", SourcePath, pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_HoldReached.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the first rsync packet");

				CStr DestroyedStagingDirectory = RootDirectory / "Backups/Test/Sync_DestroyedID/RSyncStaging";
				DMibExpect(CFile::fs_FindFiles(DestroyedStagingDirectory / "*").f_GetLen(), ==, 1);

				co_await fg_Move(DestroyedInstance).f_Destroy().f_Timeout(g_Timeout, "Timed out destroying the backup instance");
				DMibExpect(CFile::fs_FindFiles(DestroyedStagingDirectory / "*").f_GetLen(), ==, 0);

				if (pSender->m_HeldPacket)
					pSender->m_HeldPacket->f_SetException(DMibErrorInstance("Test ended the transfer"));

				co_await Subscription->f_Destroy().f_Wrap() > fg_LogError("Test", "Failed to end the rsync subscription after the backup instance shut down");
			}

			{
				DMibTestPath("Append After Replacement");

				CByteVector Original;
				Original.f_SetLen(256 * 1024);
				for (umint iByte = 0; iByte < Original.f_GetLen(); ++iByte)
					Original[iByte] = uint8((iByte * 2246822519u) >> 11);

				auto fAppended = [&](CByteVector const &_Data, ch8 const *_pAppend)
					{
						CByteVector Data = _Data;
						Data.f_Insert((uint8 const *)_pAppend, NStr::fg_StrLen(_pAppend));
						return Data;
					}
				;

				CByteVector FirstAppended = fAppended(Original, "First append");
				CByteVector SecondAppended = fAppended(FirstAppended, "Second append");

				CStr OriginalSource = RootDirectory / "AppendOriginal.bin";
				CStr ReplacementSource = RootDirectory / "AppendReplacement.bin";
				CStr SecondSource = RootDirectory / "AppendSecond.bin";
				CFile::fs_WriteFile(Original, OriginalSource);
				CFile::fs_WriteFile(FirstAppended, ReplacementSource);
				CFile::fs_WriteFile(SecondAppended, SecondSource);

				CStr CurrentPath = RootDirectory / "Backups/Test/Sync_TestID/Files/Appended.bin";

				auto fAppend = [&](CStr const &_PreviousSource, CStr const &_NewSource, bool _bCorruptData = false) -> TCFuture<void>
					{
						CByteVector Previous = CFile::fs_ReadFile(_PreviousSource);
						CByteVector New = CFile::fs_ReadFile(_NewSource);

						CBackupManagerBackup::CAppendData AppendData;
						AppendData.m_FileName = "Appended.bin";
						AppendData.m_Position = Previous.f_GetLen();
						AppendData.m_Data.f_Insert(New.f_GetArray() + Previous.f_GetLen(), New.f_GetLen() - Previous.f_GetLen());
						if (_bCorruptData)
							AppendData.m_Data[0] ^= 1;
						AppendData.m_PreviousDigest = CFile::fs_GetFileChecksum_SHA256(_PreviousSource);
						AppendData.m_ManifestFile.m_Attributes = EFileAttrib_File;
						AppendData.m_ManifestFile.m_OriginalPath = "Appended.bin";
						AppendData.m_ManifestFile.m_Length = New.f_GetLen();
						AppendData.m_ManifestFile.m_Digest = CFile::fs_GetFileChecksum_SHA256(_NewSource);

						return BackupInstance(&CBackupInstance::f_AppendData, "Appended.bin", fg_Move(AppendData));
					}
				;

				{
					TCSharedPointer<CRSyncSender> pSender = fg_Construct();
					auto Subscription = co_await fStartRSyncFrom("Appended.bin", OriginalSource, pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
					co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");
					co_await Subscription->f_Destroy();
				}

				co_await fAppend(OriginalSource, ReplacementSource).f_Timeout(g_Timeout, "Timed out appending");
				DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == FirstAppended);

				// Replace the file with identical contents so only the second append reveals a stale handle.
				{
					DMibTestPath("Replaced");

					TCSharedPointer<CRSyncSender> pSender = fg_Construct();
					auto Subscription = co_await fStartRSyncFrom("Appended.bin", ReplacementSource, pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
					co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");
					co_await Subscription->f_Destroy();

					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == FirstAppended);
				}

				co_await fAppend(ReplacementSource, SecondSource).f_Timeout(g_Timeout, "Timed out appending after the replacement");
				DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == SecondAppended);

				CByteVector ThirdAppended = fAppended(SecondAppended, "Third append");
				CStr ThirdSource = RootDirectory / "AppendThird.bin";
				CFile::fs_WriteFile(ThirdAppended, ThirdSource);

				{
					DMibTestPath("Corrupt Data");

					auto Result = co_await fAppend(SecondSource, ThirdSource, true).f_Timeout(g_Timeout, "Timed out appending corrupt data").f_Wrap();
					DMibExpectException(Result.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("Sent data results in a digest that does not match"));
					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == SecondAppended);

					// The refused append must also leave the manifest entry unchanged for the next append to be accepted.
					co_await fAppend(SecondSource, ThirdSource).f_Timeout(g_Timeout, "Timed out appending after the refused data");
					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == ThirdAppended);
				}

				{
					DMibTestPath("Changed Backup File");

					CByteVector FourthAppended = fAppended(ThirdAppended, "Fourth append");
					CStr FourthSource = RootDirectory / "AppendFourth.bin";
					CFile::fs_WriteFile(FourthAppended, FourthSource);

					// The refused append makes the server read and verify the file again at the next append.
					auto CorruptResult = co_await fAppend(ThirdSource, FourthSource, true).f_Timeout(g_Timeout, "Timed out appending corrupt data").f_Wrap();
					DMibExpectException(CorruptResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("Sent data results in a digest that does not match"));

					CByteVector ChangedFile = ThirdAppended;
					ChangedFile[0] ^= 1;
					CFile::fs_WriteFile(ChangedFile, CurrentPath);

					auto Result = co_await fAppend(ThirdSource, FourthSource).f_Timeout(g_Timeout, "Timed out appending to the changed file").f_Wrap();
					DMibExpectException(Result.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("Manifest digest does not match digest on file"));
					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == ChangedFile);

					CFile::fs_WriteFile(SecondAppended, CurrentPath);

					auto ShortResult = co_await fAppend(ThirdSource, FourthSource).f_Timeout(g_Timeout, "Timed out appending to the short file").f_Wrap();
					DMibExpectException(ShortResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("The length of the file does not match its manifest entry"));
					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == SecondAppended);

					CByteVector LongFile = fAppended(ThirdAppended, "Data after the end");
					CFile::fs_WriteFile(LongFile, CurrentPath);

					auto LongResult = co_await fAppend(ThirdSource, FourthSource).f_Timeout(g_Timeout, "Timed out appending to the long file").f_Wrap();
					DMibExpectException(LongResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("The length of the file does not match its manifest entry"));
					DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == LongFile);
				}
			}

			{
				DMibTestPath("Append To Latest");

				CStr SourceDirectory = RootDirectory / "LatestSource";
				CStr BackupDirectory = RootDirectory / "LatestBackup";
				CStr LatestPath = BackupDirectory / "Latest/Appended.bin";

				auto fData = [](ch8 const *_pData) -> CByteVector
					{
						return CByteVector((uint8 const *)_pData, NStr::fg_StrLen(_pData));
					}
				;

				auto fManifestFile = [](CByteVector const &_Data) -> CBackupManagerBackup::CManifestFile
					{
						CBackupManagerBackup::CManifestFile ManifestFile;
						ManifestFile.m_Attributes = EFileAttrib_File;
						ManifestFile.m_Flags = EDirectoryManifestSyncFlag_Append;
						ManifestFile.m_OriginalPath = "Appended.bin";
						ManifestFile.m_Length = _Data.f_GetLen();
						ManifestFile.m_Digest = CHash_SHA256::fs_DigestFromData(_Data);
						return ManifestFile;
					}
				;

				CFile::fs_CreateDirectory(SourceDirectory);
				CFile::fs_WriteFile(fData("One"), SourceDirectory / "Appended.bin");

				TCActor<CBackupSource> BackupSource = fg_ConstructActor<CBackupSource>(fg_Construct("Backup source test"), BackupDirectory);
				auto DestroyBackupSource = co_await fg_AsyncDestroy(BackupSource);

				CDirectoryManifest Manifest;
				Manifest.m_Files["Appended.bin"] = fManifestFile(fData("One"));

				auto Commit = co_await BackupSource(&CBackupSource::f_InitialCommit, "TestID", SourceDirectory, Manifest, CBackupManagerBackup::EInitialBackupFinishedFlag_None)
					.f_Timeout(g_Timeout, "Timed out committing the initial backup")
				;

				auto fAppend = [&](uint64 _Position, ch8 const *_pData, ch8 const *_pResult) -> TCFuture<void>
					{
						CIOByteVector Data;
						Data.f_Insert((uint8 const *)_pData, NStr::fg_StrLen(_pData));

						return BackupSource
							(
								&CBackupSource::f_CommitAppend
								, "TestID"
								, "Appended.bin"
								, _Position
								, fg_Move(Data)
								, CBackupManagerBackup::CManifestChange_Change{fManifestFile(fData(_pResult))}
							)
						;
					}
				;

				co_await fAppend(3, "Two", "OneTwo").f_Timeout(g_Timeout, "Timed out appending");
				DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == fData("OneTwo"));

				{
					DMibTestPath("Several Parts");

					// The client sends the entry of the complete file with each part
					co_await fAppend(6, "Th", "OneTwoThree").f_Timeout(g_Timeout, "Timed out appending the first part");
					co_await fAppend(8, "ree", "OneTwoThree").f_Timeout(g_Timeout, "Timed out appending the second part");
					DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == fData("OneTwoThree"));
				}

				{
					DMibTestPath("Missed Data");

					// Appending would leave a hole in the file
					auto Result = co_await fAppend(15, "Five", "OneTwoThreeFourFive").f_Timeout(g_Timeout, "Timed out appending after missing data").f_Wrap();
					DMibExpectException(Result.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("The latest backup of the file does not end where the data starts"));
					DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == fData("OneTwoThree"));
				}

				{
					DMibTestPath("Short File");

					CFile::fs_WriteFile(fData("OneT"), LatestPath);

					auto Result = co_await fAppend(11, "Four", "OneTwoThreeFour").f_Timeout(g_Timeout, "Timed out appending to a short file").f_Wrap();
					DMibExpectException(Result.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("The latest backup of the file does not end where the data starts"));
					DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == fData("OneT"));
				}

				{
					DMibTestPath("Missing File");

					CFile::fs_DeleteFile(LatestPath);

					auto Result = co_await fAppend(11, "Four", "OneTwoThreeFour").f_Timeout(g_Timeout, "Timed out appending to a missing file").f_Wrap();
					DMibExpectException(Result.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("The latest backup of the file is missing"));

					// The working copy of a file that the client sent again
					CFile::fs_WriteFile(fData("OneTwoThreeFour"), SourceDirectory / "Appended.bin");
					co_await BackupSource(&CBackupSource::f_Commit, "TestID", "Appended.bin", CBackupManagerBackup::CManifestChange_Change{fManifestFile(fData("OneTwoThreeFour"))})
						.f_Timeout(g_Timeout, "Timed out publishing the file again")
					;
					DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == fData("OneTwoThreeFour"));
				}

				{
					DMibTestPath("Change Of Unpublished File");

					CFile::fs_WriteFile(fData("New"), SourceDirectory / "New.bin");

					auto ManifestFile = fManifestFile(fData("New"));
					ManifestFile.m_OriginalPath = "New.bin";
					co_await BackupSource(&CBackupSource::f_Commit, "TestID", "New.bin", CBackupManagerBackup::CManifestChange_Change{ManifestFile})
						.f_Timeout(g_Timeout, "Timed out committing the file")
					;
					DMibExpectTrue(CFile::fs_ReadFile(BackupDirectory / "Latest/New.bin") == fData("New"));
				}

				{
					DMibTestPath("Rename");

					CFile::fs_WriteFile(fData("Renamed"), SourceDirectory / "Old.bin");

					auto ManifestFile = fManifestFile(fData("Renamed"));
					ManifestFile.m_Flags = EDirectoryManifestSyncFlag_None;
					ManifestFile.m_OriginalPath = "Old.bin";
					co_await BackupSource(&CBackupSource::f_Commit, "TestID", "Old.bin", CBackupManagerBackup::CManifestChange_Add{fg_TempCopy(ManifestFile)})
						.f_Timeout(g_Timeout, "Timed out committing the file")
					;

					// The directories of a removed directory can stay
					CFile::fs_CreateDirectory(BackupDirectory / "Latest/Directory/Renamed.bin/Empty");

					ManifestFile.m_OriginalPath = "Directory/Renamed.bin";
					co_await BackupSource(&CBackupSource::f_Commit, "TestID", "Directory/Renamed.bin", CBackupManagerBackup::CManifestChange_Rename{fg_TempCopy(ManifestFile), "Old.bin"})
						.f_Timeout(g_Timeout, "Timed out renaming the file")
					;
					DMibExpectTrue(CFile::fs_ReadFile(BackupDirectory / "Latest/Directory/Renamed.bin") == fData("Renamed"));
					DMibExpectFalse(CFile::fs_FileExists(BackupDirectory / "Latest/Old.bin"));

					{
						DMibTestPath("Directory With Files");

						ManifestFile.m_OriginalPath = "Directory";
						auto Result = co_await BackupSource
							(
								&CBackupSource::f_Commit
								, "TestID"
								, "Directory"
								, CBackupManagerBackup::CManifestChange_Rename{fg_TempCopy(ManifestFile), "New.bin"}
							)
							.f_Timeout(g_Timeout, "Timed out renaming the file to the name of a directory").f_Wrap()
						;
						DMibExpectFalse(Result);
						DMibExpectTrue(CFile::fs_ReadFile(BackupDirectory / "Latest/Directory/Renamed.bin") == fData("Renamed"));
						DMibExpectTrue(CFile::fs_ReadFile(BackupDirectory / "Latest/New.bin") == fData("New"));
					}
				}

				{
					DMibTestPath("File That Was Never Sent");

					auto fCommit = [&](CStr const &_Description, CStr const &_File, CBackupManagerBackup::CManifestChange const &_Change) -> TCUnsafeFuture<void>
						{
							DMibTestPath(_Description);
							auto Result = co_await BackupSource(&CBackupSource::f_Commit, "TestID", _File, _Change).f_Timeout(g_Timeout, "Timed out committing").f_Wrap();
							DMibExpectNoException(Result.f_Access());
							co_return {};
						}
					;

					CBackupManagerBackup::CManifestFile Link;
					Link.m_Attributes = EFileAttrib_Link;
					Link.m_SymlinkData = "New.bin";

					// A renamed link that the client sees as a file, because a file replaced it, until the file disappears
					auto ManifestFile = fManifestFile(fData("Unsent"));
					co_await fCommit("Add link", "Link", CBackupManagerBackup::CManifestChange_Add{fg_TempCopy(Link)});
					co_await fCommit("Rename link", "Unsent.bin", CBackupManagerBackup::CManifestChange_Rename{fg_TempCopy(ManifestFile), "Link"});
					co_await fCommit("Rename file", "Unsent/Renamed.bin", CBackupManagerBackup::CManifestChange_Rename{fg_TempCopy(ManifestFile), "Unsent.bin"});
					co_await fCommit("Remove file", "Unsent/Renamed.bin", CBackupManagerBackup::CManifestChange_Remove{});

					// The manifest has no entry for the file any longer
					co_await fCommit("Add link again", "Unsent/Renamed.bin", CBackupManagerBackup::CManifestChange_Add{fg_TempCopy(Link)});
				}

				co_await Commit.m_Subscription->f_Destroy();
			}

			{
				DMibTestPath("Failed Publication");

				CStr LatestPath = RootDirectory / "Backups/Publish/Latest/File.bin";
				CStr AppendedSource = RootDirectory / "PublishAppended.bin";

				CByteVector Original = CFile::fs_ReadFile(SourcePath);
				CByteVector Appended = Original;
				Appended.f_Insert((uint8 const *)"Appended", 8);
				CFile::fs_WriteFile(Appended, AppendedSource);

				TCActor<CBackupSource> BackupSource = fg_ConstructActor<CBackupSource>(fg_Construct("Publish source test"), RootDirectory / "Backups/Publish");
				auto DestroyBackupSource = co_await fg_AsyncDestroy(BackupSource);

				TCActor<CBackupInstance> PublishInstance = fg_ConstructActor<CBackupInstance>
					(
						fg_Construct("Publish instance test")
						, "Publish"
						, CTime::fs_NowUTC()
						, "PublishID"
						, RootDirectory
						, false
						, BackupSource
					)
				;
				auto DestroyPublishInstance = co_await fg_AsyncDestroy(PublishInstance);

				auto fRSync = [&](CStr const &_SourcePath) -> TCUnsafeFuture<TCAsyncResult<void>>
					{
						TCSharedPointer<CRSyncSender> pSender = fg_Construct();
						auto Subscription = co_await fStartRSyncOn(PublishInstance, "File.bin", _SourcePath, pSender, EDirectoryManifestSyncFlag_Append)
							.f_Timeout(g_Timeout, "Timed out starting rsync")
						;
						co_await pSender->m_TransferEnded.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the rsync to complete");
						co_return co_await Subscription->f_Destroy().f_Wrap();
					}
				;

				auto FirstResult = co_await fRSync(SourcePath);
				DMibExpectNoException(FirstResult.f_Access());
				co_await PublishInstance(&CBackupInstance::f_InitialBackupFinished, CBackupManagerBackup::EInitialBackupFinishedFlag_None)
					.f_Timeout(g_Timeout, "Timed out finishing the initial backup")
				;
				DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == Original);

				// A directory in place of the published file makes publishing fail
				CFile::fs_DeleteFile(LatestPath);
				CFile::fs_CreateDirectory(LatestPath);

				{
					DMibTestPath("Append");

					CBackupManagerBackup::CAppendData AppendData;
					AppendData.m_FileName = "File.bin";
					AppendData.m_Position = Original.f_GetLen();
					AppendData.m_Data.f_Insert((uint8 const *)"Appended", 8);
					AppendData.m_PreviousDigest = CFile::fs_GetFileChecksum_SHA256(SourcePath);
					AppendData.m_ManifestFile.m_Attributes = EFileAttrib_File;
					AppendData.m_ManifestFile.m_Flags = EDirectoryManifestSyncFlag_Append;
					AppendData.m_ManifestFile.m_OriginalPath = "File.bin";
					AppendData.m_ManifestFile.m_Length = Appended.f_GetLen();
					AppendData.m_ManifestFile.m_Digest = CFile::fs_GetFileChecksum_SHA256(AppendedSource);

					auto Result = co_await PublishInstance(&CBackupInstance::f_AppendData, "File.bin", fg_Move(AppendData)).f_Timeout(g_Timeout, "Timed out appending").f_Wrap();
					DMibExpectTrue(Result.f_HasExceptionType<CExceptionBackupManagerHashMismatch>());
					DMibExpectTrue(CFile::fs_ReadFile(RootDirectory / "Backups/Publish/Sync_PublishID/Files/File.bin") == Appended);
				}

				{
					DMibTestPath("RSync");

					auto Result = co_await fRSync(AppendedSource);
					DMibExpectTrue(Result.f_HasExceptionType<CExceptionBackupManagerHashMismatch>());
				}

				CFile::fs_DeleteDirectory(LatestPath);
				CFile::fs_WriteFile(Original, LatestPath);

				auto LastResult = co_await fRSync(AppendedSource);
				DMibExpectNoException(LastResult.f_Access());
				DMibExpectTrue(CFile::fs_ReadFile(LatestPath) == Appended);

				{
					DMibTestPath("Rotated Log");

					CStr WorkingDirectory = RootDirectory / "Backups/Publish/Sync_PublishID/Files";
					DMibExpectTrue(CFile::fs_FileExists(WorkingDirectory / "File.bin"));

					CBackupManagerBackup::CManifestFile ManifestFile;
					ManifestFile.m_Attributes = EFileAttrib_File;
					ManifestFile.m_OriginalPath = "File.bin.1";
					ManifestFile.m_Length = Appended.f_GetLen();
					ManifestFile.m_Digest = CFile::fs_GetFileChecksum_SHA256(AppendedSource);
					co_await PublishInstance(&CBackupInstance::f_ManifestChange, "File.bin.1", CBackupManagerBackup::CManifestChange_Rename{fg_Move(ManifestFile), "File.bin"})
						.f_Timeout(g_Timeout, "Timed out renaming the log")
					;
					DMibExpectTrue(CFile::fs_ReadFile(RootDirectory / "Backups/Publish/Latest/File.bin.1") == Appended);
					DMibExpect(CFile::fs_FindFiles(WorkingDirectory / "*").f_GetLen(), ==, 0);
				}
			}

			co_return {};
		};
	}
}

DMibTestRegister(CBackupManagerServerRSync_Tests, Malterlib::Cloud);
