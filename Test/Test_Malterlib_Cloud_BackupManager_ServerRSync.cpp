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

// The headers of the backup manager use the names of the namespaces above unqualified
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
		TCVector<TCPromise<CIOByteVector>> m_HeldPackets; ///< The replies that m_bHoldAfterFirstData holds, in the order they came
		umint m_iHoldPacket = 0;                          ///< 1-based index of the packet that the sender holds, 0 holds none
		umint m_nPackets = 0;
		bool m_bHoldAfterFirstData = false;               ///< The sender holds every reply after the first of at least a mebibyte
		bool m_bDataSent = false;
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
				// Larger than a packet of the sender, so a transfer takes several round trips
				Data.f_SetLen(20 * 1024 * 1024);
				for (umint iByte = 0; iByte < Data.f_GetLen(); ++iByte)
					Data[iByte] = uint8((iByte * 2654435761u) >> 13);
				CFile::fs_WriteFile(Data, SourcePath);
			}

			// A call from a host with the current protocol, as the calls of a backup client are.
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

			// The length in the directory entry of a file that another handle writes is updated lazily on Windows, so the length is read through
			// a handle of the file
			auto fStagingFileLength = [](CStr const &_Path) -> uint64
				{
					CFile File;
					File.f_Open(_Path, EFileOpen_ReadAttribs | EFileOpen_ShareAll);
					return File.f_GetLength();
				}
			;

			auto fStartRSyncOn = [&](TCActor<CBackupInstance> const &_BackupInstance, CStr const &_FileName, CStr const &_SourcePath, TCSharedPointer<CRSyncSender> const &_pSender)
				-> TCFuture<TCActorSubscriptionWithID<>>
				{
					_pSender->m_File.f_Open(_SourcePath, EFileOpen_Read | EFileOpen_ShareAll);
					_pSender->m_pServer = fg_Construct(_pSender->m_File, 8 * 1024 * 1024, ERSyncFlag_UseSHA256);

					CBackupManagerBackup::CManifestFile ManifestFile;
					ManifestFile.m_Attributes = EFileAttrib_File;
					ManifestFile.m_OriginalPath = _FileName;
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

								// The first reply of at least a mebibyte is the first that carries data of a file the client doesn't have, and the last
								// with checksums for a file it has, which the reply that carries data follows. A held reply that the test releases is sent.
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
				DMibTestPath("Ended Transfer");

				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_iHoldPacket = 1;
				auto Subscription = co_await fStartRSync("Ended.bin", pSender).f_Timeout(g_Timeout, "Timed out starting rsync");
				co_await pSender->m_HoldReached.f_Future().f_Timeout(g_Timeout, "Timed out waiting for the first rsync packet");

				// The sender ends the rsync before the transfer completed, as a backup client that stops does.
				auto DestroyResult = co_await Subscription->f_Destroy().f_Wrap();
				DMibExpectFalse(DestroyResult);
				DMibExpectException(DestroyResult.f_Access(), DMibErrorInstanceBackupManagerHashMismatch("RSync ended before the transfer completed"));

				if (pSender->m_HeldPacket)
					pSender->m_HeldPacket->f_SetException(DMibErrorInstance("Test ended the transfer"));
			}

			{
				DMibTestPath("Ended Transfer Keeps The Last Good Backup");

				// The backup keeps an unchanged file as a hard link of its last good backup in Latest.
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

				// The client has written part of the file to its staging file when the transfer ends. The sender holds every reply after the last with
				// checksums, and the test releases the first of them, which carries data, so the rest of the file doesn't reach the client.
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

				// A test that fails still ends the replies it holds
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

				// The backup manager doesn't report the write to the staging file, so it is polled for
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
				// The names are compared exactly, since on Windows the pattern "Kept.bin.*" also matches "Kept.bin"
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

				// A backup manager that exited left a staging file, and the client resumes the backup in a new instance. Files of the backup
				// whose names look like staging file names are kept.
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

				// The sender holds every reply after the first that carries data, and fails them once that data reached the staging file, as a
				// read of a truncated source does
				TCSharedPointer<CRSyncSender> pSender = fg_Construct();
				pSender->m_bHoldAfterFirstData = true;

				// A test that fails still ends the replies it holds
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

				// The backup manager reports neither the write to the staging file nor the deletion that the failed packet causes, so both are
				// polled for.
				CStopwatch Stopwatch{true};
				while (!fStaged())
				{
					if (Stopwatch.f_GetTime() > g_Timeout)
						co_return DMibErrorInstance("Timed out waiting for the rsync to write to its staging file");

					co_await fg_Timeout(0.01);
				}

				// Packets that the rsync sent before it saw the failure go through the sender again
				pSender->m_bHoldAfterFirstData = false;
				auto HeldPackets = fg_Move(pSender->m_HeldPackets);
				for (auto &HeldPacket : HeldPackets)
					HeldPacket.f_SetException(DMibErrorInstance("Source file was truncated"));

				while (!fStagedFiles().f_IsEmpty())
				{
					if (Stopwatch.f_GetTime() > g_Timeout)
						co_return DMibErrorInstance("Timed out waiting for the staging file of the failed rsync to be deleted");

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

				// A client that disconnects destroys the instance while its rsync waits for the sender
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

				co_await Subscription->f_Destroy().f_Wrap() > fg_LogError("Test", "Failed to destroy the rsync subscription of a destroyed instance");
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

				// The call is made before the lambda returns, while the data it binds lives
				auto fAppend = [&](CStr const &_PreviousSource, CStr const &_NewSource) -> TCFuture<void>
					{
						CByteVector Previous = CFile::fs_ReadFile(_PreviousSource);
						CByteVector New = CFile::fs_ReadFile(_NewSource);

						CBackupManagerBackup::CAppendData AppendData;
						AppendData.m_FileName = "Appended.bin";
						AppendData.m_Position = Previous.f_GetLen();
						AppendData.m_Data.f_Insert(New.f_GetArray() + Previous.f_GetLen(), New.f_GetLen() - Previous.f_GetLen());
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

				// The append opens the file of the backup and keeps it open for the next append.
				co_await fAppend(OriginalSource, ReplacementSource).f_Timeout(g_Timeout, "Timed out appending");
				DMibExpectTrue(CFile::fs_ReadFile(CurrentPath) == FirstAppended);

				// An rsync of identical contents replaces the file of the backup with a new one.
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
			}

			co_return {};
		};
	}
}

DMibTestRegister(CBackupManagerServerRSync_Tests, Malterlib::Cloud);
