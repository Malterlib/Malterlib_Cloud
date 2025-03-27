// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_CodeSigningManager.h"

#include <Mib/Concurrency/LogError>
#include <Mib/Cryptography/SignFiles>
#include <Mib/Cryptography/RandomID>
#include <Mib/Encoding/Base64>
#include <Mib/Encoding/JsonShortcuts>
#include <Mib/File/File>

namespace NMib::NCloud::NCodeSigningManager
{
	namespace
	{
		struct CSigningDirectories
		{
			CStr m_InputDirectory;
		};

		constexpr EFileAttrib gc_FilePermissions = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid;
		constexpr EFileAttrib gc_ExecutePermissions = EFileAttrib_UserExecute | EFileAttrib_GroupExecute | EFileAttrib_EveryoneExecute;

		TCFuture<CSigningDirectories> fg_PrepareSigningDirectories(CStr _WorkingDirectory)
		{
			auto BlockingActor = fg_BlockingActor();

			auto InputDirectory = _WorkingDirectory / "Input";

			co_await
				(
					g_Dispatch(BlockingActor) / [WorkingDirectory = _WorkingDirectory]() -> TCFuture<void>
					{
						auto Capture = co_await (g_CaptureExceptions % "Cannot create the signing job directory");

						// EReceiveFlag_FailOnExisting requires the input directory to be absent.
						CFile::fs_CreateDirectory(WorkingDirectory);

						co_return {};
					}
				)
			;

			CSigningDirectories Directories;
			Directories.m_InputDirectory = fg_Move(InputDirectory);

			co_return fg_Move(Directories);
		}

		TCFuture<void> fg_CleanupSigningDirectory(CStr _Path)
		{
			if (_Path.f_IsEmpty())
				co_return {};

			auto BlockingActor = fg_BlockingActor();

			co_await
				(
					g_Dispatch(BlockingActor) / [Path = fg_Move(_Path)]() -> TCFuture<void>
					{
						auto Capture = co_await (g_CaptureExceptions % "Cannot remove the signing job directory");

						if (CFile::fs_FileExists(Path))
							CFile::fs_DeleteDirectoryRecursive(Path);

						co_return {};
					}
				)
			;

			co_return {};
		}

		TCFuture<TCVector<CFile::CFoundFile>> fg_FindFiles(CStr _Directory)
		{
			auto BlockingActor = fg_BlockingActor();

			auto Result = co_await
				(
					g_Dispatch(BlockingActor) / [Directory = fg_Move(_Directory)]() -> TCFuture<TCVector<CFile::CFoundFile>>
					{
						auto Capture = co_await (g_CaptureExceptions % "Cannot list the upload directory");

						CFile::CFindFilesOptions Options(Directory / "*", false);
						co_return CFile::fs_FindFiles(Options);
					}
				)
			;

			co_return fg_Move(Result);
		}
	}

	TCFuture<NCloud::CCodeSigningManager::CSignFiles::CResult> CCodeSigningManagerActor::CCodeSigningInterface::f_SignFiles(NCloud::CCodeSigningManager::CSignFiles _Params)
	{
		auto pThis = m_pThis;

		auto CallingHostInfo = fg_GetCallingHostInfo();
		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		auto Auditor = pThis->mp_State.f_Auditor("CodeSigning/SignFiles", CallingHostInfo);

		TCVector<CSigningCertKey> FoundSigningCertKeys;

		for (auto &SigningCert : pThis->mp_SigningCerts)
		{
			auto &Key = SigningCert.f_GetKey();

			if (_Params.m_Authority && Key.m_Authority != *_Params.m_Authority)
				continue;

			if (_Params.m_SigningCert && Key.m_Name != *_Params.m_SigningCert)
				continue;

			FoundSigningCertKeys.f_Insert(Key);
		}

		auto fGetSignPermission = [](CSigningCertKey const &_Key) -> CStr
			{
				return fg_Format("CodeSigningManager/Sign/{}/{}", _Key.m_Authority, _Key.m_Name);
			}
		;

		TCMap<CStr, TCVector<CPermissionQuery>> Permissions;
		Permissions["Command"] = {{"CodeSigningManager/CommandAll", "CodeSigningManager/Command/SignFiles"}};

		for (auto &Key : FoundSigningCertKeys)
		{
			auto SignPermission = fGetSignPermission(Key);
			Permissions[SignPermission] =
				{
					CPermissionQuery{{"CodeSigningManager/SignAll", SignPermission}}.f_Wildcard(true).f_Description(fg_Format("Sign with '{}/{}'", Key.m_Authority, Key.m_Name))
				}
			;
		}

		auto HasPermissions = co_await (pThis->mp_Permissions.f_HasPermissions("Sign a file or directory", Permissions, CallingHostInfo) % "Cannot check signing permissions" % Auditor);

		if (!HasPermissions["Command"])
			co_return Auditor.f_AccessDenied("for SignFiles. Check signing permissions and authentication.", Permissions["Command"]);

		if (FoundSigningCertKeys.f_IsEmpty())
			co_return Auditor.f_Exception("No signing certificate matches authority {} and certificate name {}"_f << _Params.m_Authority << _Params.m_SigningCert);

		TCVector<CSigningCertKey> PermittedSigningCertKeys;
		for (auto &Key : FoundSigningCertKeys)
		{
			if (HasPermissions[fGetSignPermission(Key)])
				PermittedSigningCertKeys.f_Insert(Key);
		}

		if (PermittedSigningCertKeys.f_IsEmpty())
			co_return Auditor.f_AccessDenied("(no permission to use a matching certificate)", Permissions[fGetSignPermission(FoundSigningCertKeys[0])]);

		if (PermittedSigningCertKeys.f_GetLen() != 1)
		{
			co_return Auditor.f_Exception
				(
					"{} permitted certificates match authority {} and name {}. Select one."_f << PermittedSigningCertKeys.f_GetLen() << _Params.m_Authority << _Params.m_SigningCert
				)
			;
		}

		if (!_Params.m_FilesGenerator.f_IsValid())
			co_return Auditor.f_Exception("The signing request has no upload stream");

		if (_Params.m_QueueSize > gc_IdealNetworkQueueSize)
			co_return Auditor.f_Exception("The requested receive pipeline size exceeds the signing manager's limit");

		auto Format = NCryptography::ESignatureFormat::mc_Manifest;
		switch (_Params.m_Format)
		{
		case ESignatureFormat::mc_Manifest: break;
		case ESignatureFormat::mc_Detached: Format = NCryptography::ESignatureFormat::mc_Detached; break;
		default: co_return Auditor.f_Exception("Unsupported signature format {}"_f << uint32(_Params.m_Format));
		}

		CSigningCertKey SigningKey = PermittedSigningCertKeys.f_GetFirst();

		auto CertificateAndKey = co_await (pThis->fp_SigningCert_FetchCertificateAndKey(SigningKey) % "Cannot retrieve the signing certificates and keys" % Auditor);

		CTime ExpirationTime;
		{
			auto CaptureScope = co_await (g_CaptureExceptions % "Cannot read the signing certificate expiration times");
			ExpirationTime = fg_Min
				(
					CCertificate::fs_GetCertificateExpirationTime(CertificateAndKey.m_Certificate)
					, CCertificate::fs_GetCertificateExpirationTime(CertificateAndKey.m_PostQuantumCertificate)
				)
			;
		}

		if (ExpirationTime <= CTime::fs_NowUTC())
			co_return Auditor.f_Exception("At least one signing certificate for '{}' has expired"_f << SigningKey);

		CStr JobID = fg_RandomID(pThis->mp_SignSessions);
		CStr WorkDirectory = pThis->mp_State.m_RootDirectory / "CodeSigningJobs" / JobID;
		pThis->mp_SignSessions[JobID].m_WorkDirectory = WorkDirectory;

		auto SessionSubscription = g_ActorSubscription / [pThis, JobID, WorkingDirectory = WorkDirectory]() -> TCFuture<void>
			{
				TCFutureVector<void> DestroyTasks;
				if (auto *pSession = pThis->mp_SignSessions.f_FindEqual(JobID))
				{
					if (pSession->m_FileTransferReceive)
						fg_Move(pSession->m_FileTransferReceive).f_Destroy() > DestroyTasks;
					pThis->mp_SignSessions.f_Remove(JobID);
				}

				co_await fg_AllDoneWrapped(DestroyTasks);

				co_await fg_CleanupSigningDirectory(WorkingDirectory);

				co_return {};
			}
		;

		auto DirectoriesResult = co_await fg_PrepareSigningDirectories(WorkDirectory).f_Wrap();
		if (!DirectoriesResult)
		{
			pThis->mp_SignSessions.f_Remove(JobID);
			co_return Auditor.f_Exception(DirectoriesResult.f_GetExceptionStr());
		}

		// Shutdown can remove the session while the directory is being created.
		auto *pSession = pThis->mp_SignSessions.f_FindEqual(JobID);
		if (!pSession)
			co_return Auditor.f_Exception("The signing session ended before the upload started");

		pSession->m_InputDirectory = DirectoriesResult->m_InputDirectory;
		// The manifest describes the uploaded copy. Dropping its execute bits can make the original fail verification.
		pSession->m_FileTransferReceive = fg_ConstructActor<NCloud::CFileTransferReceive>(pSession->m_InputDirectory, gc_FilePermissions | gc_ExecutePermissions, gc_FilePermissions);

		auto ReceiveFuture = pSession->m_FileTransferReceive
			(
				&NCloud::CFileTransferReceive::f_ReceiveFiles
				, NCloud::CFileTransferSendDownloadFile::fs_TranslateGenerator<NCloud::CFileTransferSendDownloadFile>(fg_Move(_Params.m_FilesGenerator))
				, _Params.m_QueueSize ? fg_Max(_Params.m_QueueSize, uint64(gc_IdealIoSize)) : gc_IdealNetworkQueueSize
				, NCloud::CFileTransferReceive::EReceiveFlag_FailOnExisting
			)
			.f_Call()
		;

		auto SignFuture = fg_CallSafe
			(
				[
					InputDirectory = pSession->m_InputDirectory
					, ReceiveFuture = fg_Move(ReceiveFuture)
					, Auditor
					, SigningKey
					, CertificateAndKey = fg_Move(CertificateAndKey)
					, TimestampOptions = pThis->mp_TimestampOptions
					, Format
				]
				mutable -> TCFuture<CEJsonSorted>
				{
					auto ReceiveResult = co_await (fg_Move(ReceiveFuture) % "Cannot receive the signing input" % Auditor);
					Auditor.f_Info("Received {ns } bytes at {fe2} MB/s"_f << ReceiveResult.m_nBytes << (ReceiveResult.f_BytesPerSecond() / 1'000'000.0));

					auto Files = co_await fg_FindFiles(InputDirectory).f_Wrap();
					if (!Files)
						co_return Auditor.f_Exception(fg_Format("Cannot inspect the upload: {}", Files.f_GetExceptionStr()));

					if (Files->f_IsEmpty())
						co_return Auditor.f_Exception("The upload contains no file or directory to sign");

					if (Files->f_GetLen() > 1)
						co_return Auditor.f_Exception("Upload a single file or directory per signing request");

					CStr ExecutablePath = (*Files)[0].m_Path;
					CStr ExecutableName = CFile::fs_GetFile((*Files)[0].m_Path);

					auto fGetSignatureJson = NCryptography::fg_SignFiles
						(
							fg_Move(ExecutablePath)
							, fg_Move(CertificateAndKey.m_Key)
							, fg_Move(CertificateAndKey.m_Certificate)
							, NCryptography::EDigestType_SHA512
							, fg_Move(TimestampOptions)
							, Format
							, {.m_PrivateKey = fg_Move(CertificateAndKey.m_PostQuantumKey), .m_Certificate = fg_Move(CertificateAndKey.m_PostQuantumCertificate)}
						)
					;
					auto SignatureJson = co_await fGetSignatureJson();
					SignatureJson["AuthorityName"] = SigningKey.m_Authority;
					SignatureJson["CertificateName"] = SigningKey.m_Name;

					{
						auto LogJson = SignatureJson;
						NCryptography::fg_ExtractPostQuantumCertificate(LogJson); // Keep the large ML-DSA-87 certificate out of the audit log.
						Auditor.f_Info("Generated signature (post-quantum certificate shown by digest)\n{}"_f << LogJson.f_ToString().f_Indent("    "));
					}

					co_return fg_Move(SignatureJson);
				}
			)
		;

		NCloud::CCodeSigningManager::CSignFiles::CResult Result;
		Result.m_fGetSignature = g_ActorFunctor(fg_Move(SessionSubscription)) / [SignFuture = fg_Move(SignFuture), Auditor] mutable -> TCFuture<CEJsonSorted>
			{
				if (!SignFuture.f_IsValid())
					co_return Auditor.f_Exception("Each signing request can return its signature only once");

				co_return co_await (fg_Move(SignFuture) % Auditor);
			}
		;

		Auditor.f_Info("Accepted the signing request");

		co_return Result;
	}

	TCFuture<void> CCodeSigningManagerActor::fp_Publish()
	{
		co_await mp_CodeSigningInterface.f_Publish<NCloud::CCodeSigningManager>(mp_State.m_DistributionManager, this);
		co_return {};
	}
}
