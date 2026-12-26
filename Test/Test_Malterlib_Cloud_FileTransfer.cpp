// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Cloud/FileTransfer>
#include <Mib/File/File>
#include <Mib/Test/Exception>

using namespace NMib;
using namespace NMib::NConcurrency;
using namespace NMib::NFile;
using namespace NMib::NStr;
using namespace NMib::NCloud;
using namespace NMib::NStorage;
using namespace NMib::NTest;

namespace
{
	fp64 g_Timeout = 60.0 * gc_TimeoutMultiplier;

	struct CFileTransfer_Tests : public NMib::NTest::CTest
	{
		void f_DoTests();
	};

	void CFileTransfer_Tests::f_DoTests()
	{
		DMibTestSuite("Sender Errors") -> TCFuture<void>
		{
			CStr RootDirectory = CFile::fs_GetProgramDirectory() / "FileTransferTests";
			fg_TestAddCleanupPath(RootDirectory);

			CStr SourcePath = RootDirectory / "Source.txt";
			CStr DestinationPath = RootDirectory / "Destination";
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [RootDirectory, SourcePath]
						{
							if (CFile::fs_FileExists(RootDirectory))
								CFile::fs_DeleteDirectoryRecursive(RootDirectory);

							CFile::fs_CreateDirectory(RootDirectory);
							CFile::fs_WriteStringToFile(SourcePath, "Source");
						}
					)
				;
			}

			{
				DMibTestPath("Missing Source File Fails The Receive");

				TCActor<CFileTransferSend> Send = fg_ConstructActor<CFileTransferSend>(SourcePath);
				auto DestroySend = co_await fg_AsyncDestroy(Send);

				auto SendFiles = co_await Send(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions{}).f_Timeout(g_Timeout, "Timed out sending files");

				{
					auto BlockingActorCheckout = fg_BlockingActor();
					co_await
						(
							g_Dispatch(BlockingActorCheckout) / [SourcePath]
							{
								CFile::fs_DeleteFile(SourcePath);
							}
						)
					;
				}

				TCActor<CFileTransferReceive> Receive = fg_ConstructActor<CFileTransferReceive>(DestinationPath);
				auto DestroyReceive = co_await fg_AsyncDestroy(Receive);

				auto ReceiveResult = co_await Receive
					(
						&CFileTransferReceive::f_ReceiveFiles
						, fg_Move(SendFiles.m_FilesGenerator)
						, NFile::gc_IdealNetworkQueueSize
						, CFileTransferReceive::EReceiveFlag_None
					)
					.f_Timeout(g_Timeout, "Timed out receiving files").f_Wrap()
				;

				// Check for the file name on both sides so a timeout cannot satisfy the test.
				DMibExpectFalse(bool(ReceiveResult));
				DMibExpect(ReceiveResult.f_GetExceptionStr().f_Find("Source.txt"), >=, 0);

				auto SendResult = co_await fg_Move(SendFiles.m_Result).f_Timeout(g_Timeout, "Timed out waiting for the send result").f_Wrap();
				DMibExpectFalse(bool(SendResult));
				DMibExpect(SendResult.f_GetExceptionStr().f_Find("Source.txt"), >=, 0);
			}

			co_return {};
		};

		DMibTestSuite("Sender Result") -> TCFuture<void>
		{
			CStr RootDirectory = CFile::fs_GetProgramDirectory() / "FileTransferResultTests";
			fg_TestAddCleanupPath(RootDirectory);

			CStr SourceDirectory = RootDirectory / "Source";
			{
				auto BlockingActorCheckout = fg_BlockingActor();
				co_await
					(
						g_Dispatch(BlockingActorCheckout) / [RootDirectory, SourceDirectory]
						{
							if (CFile::fs_FileExists(RootDirectory))
								CFile::fs_DeleteDirectoryRecursive(RootDirectory);

							CFile::fs_CreateDirectory(SourceDirectory / "First");
							CFile::fs_CreateDirectory(SourceDirectory / "Second");
						}
					)
				;
			}

			{
				DMibTestPath("Released Entries Do Not End The Transfer");

				TCActor<CFileTransferSend> Send = fg_ConstructActor<CFileTransferSend>(SourceDirectory);
				auto DestroySend = co_await fg_AsyncDestroy(Send);

				auto SendFiles = co_await Send(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions{}).f_Timeout(g_Timeout, "Timed out sending files");

				umint nEntries = 0;
				for (auto iFile = co_await fg_Move(SendFiles.m_FilesGenerator).f_GetSimpleIterator(); iFile; co_await ++iFile)
				{
					++nEntries;
					co_await fg_Move((*iFile).m_fGetDataGenerator).f_Destroy();
					DMibExpectFalse(SendFiles.m_Result.f_IsSet())(ETestFlag_Aggregated);
				}

				DMibExpect(nEntries, ==, 3);

				auto Result = co_await fg_Move(SendFiles.m_Result).f_Timeout(g_Timeout, "Timed out waiting for the send result").f_Wrap();
				DMibExpectTrue(bool(Result));
			}

			{
				DMibTestPath("A Dropped List Aborts The Transfer");

				TCActor<CFileTransferSend> Send = fg_ConstructActor<CFileTransferSend>(SourceDirectory);
				auto DestroySend = co_await fg_AsyncDestroy(Send);

				auto SendFiles = co_await Send(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions{}).f_Timeout(g_Timeout, "Timed out sending files");

				{
					auto iFile = co_await fg_Move(SendFiles.m_FilesGenerator).f_GetSimpleIterator();
					DMibAssertTrue(bool(iFile));
					co_await fg_Move((*iFile).m_fGetDataGenerator).f_Destroy();
				}

				auto Result = co_await fg_Move(SendFiles.m_Result).f_Timeout(g_Timeout, "Timed out waiting for the send result").f_Wrap();
				DMibExpect(Result.f_GetExceptionStr(), ==, "File transfer aborted");
			}

			{
				DMibTestPath("A List Dropped Before The First Entry Aborts The Transfer");

				TCActor<CFileTransferSend> Send = fg_ConstructActor<CFileTransferSend>(SourceDirectory);
				auto DestroySend = co_await fg_AsyncDestroy(Send);

				auto SendFiles = co_await Send(&CFileTransferSend::f_SendFiles, CFileTransferSend::CSendFilesOptions{}).f_Timeout(g_Timeout, "Timed out sending files");
				{
					auto DroppedGenerator = fg_Move(SendFiles.m_FilesGenerator);
				}

				auto Result = co_await fg_Move(SendFiles.m_Result).f_Timeout(g_Timeout, "Timed out waiting for the send result").f_Wrap();
				DMibExpect(Result.f_GetExceptionStr(), ==, "File transfer aborted");
			}

			co_return {};
		};
	}

	DMibTestRegister(CFileTransfer_Tests, Malterlib::Cloud);
}
