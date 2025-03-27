// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Cloud/CodeSigningManager>
#include <Mib/Cloud/FileTransfer>
#include <Mib/CommandLine/TableRenderer>
#include <Mib/Concurrency/DistributedActor>
#include <Mib/Concurrency/LogError>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Cryptography/RandomID>
#include <Mib/Encoding/JsonShortcuts>
#include <Mib/File/File>

#include "Malterlib_Cloud_App_CloudClient.h"

namespace NMib::NCloud::NCloudClient
{
	namespace
	{
		TCFuture<bool> fg_ValidateInputFile(CStr _Path)
		{
			auto BlockingActor = fg_BlockingActor();

			auto Result = co_await
				(
					g_Dispatch(BlockingActor) / [Path = fg_Move(_Path)]() -> TCFuture<bool>
					{
						auto Capture = co_await (g_CaptureExceptions % "Cannot check the input path");
						if (!CFile::fs_FileExists(Path))
							co_return false;
						co_return true;
					}
				)
				.f_Wrap()
			;

			if (!Result)
				co_return Result.f_GetException();

			co_return *Result;
		}
	}

	void CCloudClientAppActor::fp_CodeSigningManager_RegisterCommands(CDistributedAppCommandLineSpecification::CSection _Section)
	{
		_Section.f_RegisterCommand
			(
				{
					"Names"_o= _o["--code-signing-manager-sign-files"]
					, "Description"_o= "Request classical and post-quantum signatures for one file or directory."
					, "Options"_o=
					{
						"CodeSigningHost?"_o=
						{
							"Names"_o= _o["--host"]
							, "Default"_o= ""
							, "Description"_o= "Select a host ID when more than one signing manager is available."
						}
						, "Authority?"_o=
						{
							"Names"_o= _o["--authority"]
							, "Type"_o= ""
							, "Description"_o= "Select certificates issued by this authority."
						}
						, "SigningCert?"_o=
						{
							"Names"_o= _o["--signing-cert"]
							, "Type"_o= ""
							, "Description"_o= "Select a signing certificate by name. Exactly one permitted authority and name combination must match."
						}
						, "Input"_o=
						{
							"Names"_o= _o["--input"]
							, "Type"_o= ""
							, "Description"_o= "Path to the file or directory. For a symbolic link, specify its target."
						}
						, "Output?"_o=
						{
							"Names"_o= _o["--output", "-o"]
							, "Type"_o= ""
							, "Description"_o= "JSON file path (default <input>.signature.json) or detached file prefix (default <input>). "
							"Keep output files outside the signed input."
						}
						, "Format?"_o=
						{
							"Names"_o= _o["--format"]
							, "Default"_o= "json"
							, "Type"_o= COneOf{"json", "detached"}
							, "Description"_o= "Choose the signature format.\n"
							"json writes both signatures and the manifest of a file or directory for verification with Malterlib.\n"
							"detached requires one regular file. It writes the classical SHA-512 signature over the file bytes (.sig), "
							"its certificate (.crt), the timestamp (.tst), the ML-DSA-87 signature (.pq.sig) and its certificate (.pq.crt)."
						}
						, "Stdout?"_o=
						{
							"Names"_o= _o["--stdout"]
							, "Default"_o= false
							, "Description"_o= "Write JSON to standard output. Overrides --output and requires --format json."
						}
						, "QueueSize?"_o=
						{
							"Names"_o= _o["--queue-size"]
							, "Default"_o= int64(gc_IdealNetworkQueueSize)
							, "Description"_o= "Size of the signing manager's receive pipeline in bytes. The client requests at least 128 KiB. The manager uses at least 1 MiB."
						}
						, "CurrentDirectory?"_o=
						{
							"Names"_o= _o[]
							, "Default"_o= CFile::fs_GetCurrentDirectory()
							, "Hidden"_o= true
							, "Description"_o= "Base directory for relative input and output paths."
						}
					}
				}
				, [this](CEJsonSorted &&_Params, NStorage::TCSharedPointer<CCommandLineControl> &&_pCommandLine)
				{
					return fp_CommandLine_CodeSigningManager_SignFiles(fg_Move(_Params), fg_Move(_pCommandLine));
				}
				, EDistributedAppCommandFlag_WaitForRemotes
			)
		;
	}

	TCFuture<void> CCloudClientAppActor::fp_CodeSigningManager_SubscribeToServers()
	{
		if (!mp_CodeSigningManagers.m_Actors.f_IsEmpty())
			co_return {};

		DMibLogWithCategory(Malterlib/Cloud/CloudClient, Info, "Looking for trusted code signing managers");

		auto Subscription = co_await mp_State.m_TrustManager->f_SubscribeTrustedActors<CCodeSigningManager>().f_Wrap();

		if (!Subscription)
		{
			DMibLogWithCategory(Malterlib/Cloud/CloudClient, Error, "Cannot subscribe to trusted code signing managers: {}", Subscription.f_GetExceptionStr());
			co_return Subscription.f_GetException();
		}

		mp_CodeSigningManagers = fg_Move(*Subscription);

		if (mp_CodeSigningManagers.m_Actors.f_IsEmpty())
			co_return DMibErrorInstance("No signing interface is available for 'com.malterlib/Cloud/CodeSigningManager'.");

		co_return {};
	}

	TCFuture<TCVector<TCTrustedActor<CCodeSigningManager>>> CCloudClientAppActor::fp_CodeSigningManager_GetManagers(CStr _Host)
	{
		if (!_Host.f_IsEmpty())
		{
			CStr Error;
			auto *pManager = mp_CodeSigningManagers.f_GetOneActor(_Host, Error);
			if (!pManager)
				co_return DMibErrorInstance("Cannot select a code signing manager on host '{}': {}"_f << _Host << Error);

			co_return {*pManager};
		}

		TCVector<TCTrustedActor<CCodeSigningManager>> Managers;
		for (auto &Actor : mp_CodeSigningManagers.m_Actors)
			Managers.f_Insert(Actor);

		if (Managers.f_IsEmpty())
			co_return DMibErrorInstance("No signing interface is available.");

		co_return fg_Move(Managers);
	}

	TCFuture<uint32> CCloudClientAppActor::fp_CommandLine_CodeSigningManager_SignFiles(CEJsonSorted const _Params, NStorage::TCSharedPointer<CCommandLineControl> _pCommandLine)
	{
		CStr Host = _Params["CodeSigningHost"].f_String();
		uint64 QueueSize = _Params["QueueSize"].f_Integer();
		if (QueueSize < 128 * 1024)
			QueueSize = 128 * 1024;

		CStr CurrentDirectory = _Params["CurrentDirectory"].f_String();
		bool bOutputToStdout = _Params["Stdout"].f_Boolean();
		bool bDetached = _Params["Format"].f_String() == "detached";

		if (bDetached && bOutputToStdout)
			co_return DMibErrorInstance("--format detached writes five files. Omit --stdout.");

		CStr InputPath = CFile::fs_GetExpandedPath(_Params["Input"].f_String(), CurrentDirectory);
		while (InputPath.f_GetLen() > 1 && InputPath.f_EndsWith("/"))
			InputPath = InputPath.f_Left(InputPath.f_GetLen() - 1);

		CStr OutputPath;
		if (auto *pOutput = _Params.f_GetMember("Output"))
			OutputPath = CFile::fs_GetExpandedPath(pOutput->f_String(), CurrentDirectory);
		else
			OutputPath = bDetached ? InputPath : CStr("{}.signature.json"_f << InputPath);

		if (InputPath.f_IsEmpty())
			co_return DMibErrorInstance("Specify the path to sign with --input.");

		TCVector<CStr> OutputFiles;
		if (bDetached)
			OutputFiles = {OutputPath + ".sig", OutputPath + ".crt", OutputPath + ".tst", OutputPath + ".pq.sig", OutputPath + ".pq.crt"};
		else if (!bOutputToStdout)
			OutputFiles = {OutputPath};

		for (auto const &OutputFile : OutputFiles)
		{
			if (OutputFile == InputPath || OutputFile.f_StartsWith(InputPath + "/"))
				co_return DMibErrorInstance("Writing '{}' would change the signed input. Choose another path with --output."_f << OutputFile);
		}

		if (!co_await fg_ValidateInputFile(InputPath))
			co_return DMibErrorInstance("No file or directory exists at '{}'."_f << InputPath);

		{
			auto BlockingActorCheckout = fg_BlockingActor();
			bool bIsLink = co_await
				(
					g_Dispatch(BlockingActorCheckout) / [InputPath]
					{
						return CFile::fs_FileExists(InputPath, EFileAttrib_Link);
					}
				)
			;

			if (bIsLink)
				co_return DMibErrorInstance("'{}' is a link. Pass its target to --input."_f << InputPath);
		}

		co_await fp_CodeSigningManager_SubscribeToServers().f_Timeout(mp_Timeout, "Timed out subscribing to trusted code signing managers");

		auto Managers = co_await fp_CodeSigningManager_GetManagers(Host);

		if (Host.f_IsEmpty() && Managers.f_GetLen() > 1)
			co_return DMibErrorInstance("Several code signing managers are available. Select one with --host.");

		auto &TrustedActor = Managers[0];
		auto const &HostInfo = TrustedActor.m_TrustInfo.m_HostInfo;

		TCActor<CFileTransferSend> UploadSend = fg_Construct(InputPath, QueueSize);
		auto DestroyUploadSend = co_await fg_AsyncDestroy(UploadSend);

		auto SendFiles = co_await UploadSend.f_Bind<&CFileTransferSend::f_SendFiles>(CFileTransferSend::CSendFilesOptions{.m_bIncludeRootDirectoryName = true, .m_bFailOnError = true});

		CCodeSigningManager::CSignFiles Request;

		if (auto *pValue = _Params.f_GetMember("Authority"))
			Request.m_Authority = pValue->f_String();

		if (auto *pValue = _Params.f_GetMember("SigningCert"))
			Request.m_SigningCert = pValue->f_String();

		Request.m_QueueSize = QueueSize;

		if (bDetached)
			Request.m_Format = CCodeSigningManager::ESignatureFormat::mc_Detached;

		TCAsyncGeneratorWithID<CCodeSigningManager::CDownloadFile> FilesGenerator = CFileTransferSendDownloadFile::fs_TranslateGenerator<CCodeSigningManager::CDownloadFile>
			(
				fg_Move(SendFiles.m_FilesGenerator)
			)
		;

		FilesGenerator.f_SetSubscription(fg_Move(SendFiles.m_Subscription));
		Request.m_FilesGenerator = fg_Move(FilesGenerator);

		auto UploadFuture = fg_Move(SendFiles.m_Result);

		auto StartResult = co_await
			(
				TrustedActor.m_Actor.f_CallActor(&CCodeSigningManager::f_SignFiles)(fg_Move(Request)).f_Timeout(mp_Timeout, "Timed out waiting for the manager to accept the signing request")
				% ("Could not start signing on '{}'"_f << HostInfo.f_GetDesc())
			)
			.f_Wrap()
		;
		if (!StartResult)
		{
			fg_Move(UploadFuture).f_DiscardResult(); // The upload is aborted too, and the error of the manager says why.

			co_return StartResult.f_GetException();
		}

		auto SignResult = fg_Move(*StartResult);

		auto DestroySignResult = co_await fg_AsyncDestroy
			(
				[&] -> TCFuture<void>
				{
					auto fGetSignature = fg_Move(SignResult.m_fGetSignature);
					co_await fg_Move(fGetSignature).f_Destroy();
					co_return {};
				}
			)
		;

		auto UploadResult = co_await (fg_Move(UploadFuture) % ("Could not upload the input to '{}'"_f << HostInfo.f_GetDesc())).f_Wrap();
		if (!UploadResult)
		{
			if (UploadResult.f_GetExceptionStr().f_Find("File transfer aborted") >= 0)
			{
				co_await
					(
						SignResult.m_fGetSignature().f_Timeout(mp_Timeout, "Timed out waiting for the manager to explain why it stopped the upload")
						% ("Signing on '{}' failed"_f << HostInfo.f_GetDesc())
					)
				;
			}

			co_return UploadResult.f_GetException();
		}

		auto UploadTransfer = fg_Move(*UploadResult);

		auto Signature = co_await (SignResult.m_fGetSignature() % ("Could not retrieve the signature from '{}'"_f << HostInfo.f_GetDesc()));

		auto AnsiEncoding = _pCommandLine->f_AnsiEncoding();
		auto FormatFlags = AnsiEncoding.f_Flags();
		CStr ExecutableName = CFile::fs_GetFile(InputPath);

		*_pCommandLine %= "Signed by the manager on '{}'\n"_f << HostInfo.f_GetDescColored(FormatFlags);
		*_pCommandLine %= "  Uploaded {ns } bytes at {fe2} MB/s\n"_f << UploadTransfer.m_nBytes << (UploadTransfer.f_BytesPerSecond() / 1'000'000.0);

		CStr SignatureJson = Signature.f_ToString();

		if (bDetached)
		{
			auto BlockingActor = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActor)
					/ [OutputPath, Signature = fg_Move(Signature)]()
					{
						CFile::fs_CreateDirectoryForFile(OutputPath);
						CFile::fs_WriteFile(Signature["Signature"].f_Binary(), OutputPath + ".sig");
						CFile::fs_WriteFile(Signature["Certificate"].f_Binary(), OutputPath + ".crt");
						CFile::fs_WriteFile(Signature["TimestampToken"].f_Binary(), OutputPath + ".tst");
						CFile::fs_WriteFile(Signature["PostQuantum"]["Signature"].f_Binary(), OutputPath + ".pq.sig");
						CFile::fs_WriteFile(Signature["PostQuantum"]["Certificate"].f_Binary(), OutputPath + ".pq.crt");
					}
					% ("Cannot write detached signature files with prefix '{}'"_f << OutputPath)
				)
			;

			*_pCommandLine %= "  Wrote {}.sig and the matching .crt, .tst, .pq.sig and .pq.crt files\n"_f << OutputPath;
			co_await _pCommandLine->f_StdErr("");
		}
		else if (bOutputToStdout)
		{
			co_await _pCommandLine->f_StdErr("");
			co_await _pCommandLine->f_StdOut(SignatureJson);
		}
		else
		{
			auto BlockingActor = fg_BlockingActor();
			co_await
				(
					g_Dispatch(BlockingActor)
					/ [OutputPath, SignatureJson]()
					{
						CFile::fs_CreateDirectoryForFile(OutputPath);
						CFile::fs_WriteStringToFile(OutputPath, SignatureJson, false);
					}
					% ("Cannot write the JSON signature to '{}'"_f << OutputPath)
				)
			;

			*_pCommandLine %= "  Wrote the JSON signature to {}\n"_f << OutputPath;
			co_await _pCommandLine->f_StdErr("");
		}

		co_return 0;
	}
}
