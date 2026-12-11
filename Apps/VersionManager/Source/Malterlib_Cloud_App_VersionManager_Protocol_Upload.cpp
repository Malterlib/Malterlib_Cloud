// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <Mib/Core/Core>
#include <Mib/Daemon/Daemon>
#include <Mib/Concurrency/DistributedActor>
#include <Mib/Concurrency/DistributedActorTrustManager>
#include <Mib/Concurrency/DistributedActorTrustManagerDatabases/JsonDirectory>
#include <Mib/Concurrency/ActorSubscription>
#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Concurrency/LogError>

#include "Malterlib_Cloud_App_VersionManager.h"
#include "Malterlib_Cloud_App_VersionManager_Server.h"

namespace NMib::NCloud::NVersionManager
{
	CVersionManagerDaemonActor::CServer::CVersionUpload::~CVersionUpload()
	{
		if (m_FileTransferReceive)
			fg_Move(m_FileTransferReceive).f_Destroy() > fg_LogWarning("VersionUpload", "Failed to destroy file transfer receive in destructor");

		if (m_DownloadSubscription)
			fg_Exchange(m_DownloadSubscription, nullptr)->f_Destroy() > fg_LogWarning("VersionUpload", "Failed to destroy download subscription in destructor");
	}

	CVersionManagerDaemonActor::CServer::CVersionUpload::CVersionUpload()
	{
	}

	static constexpr EFileAttrib gc_FilePermissions = EFileAttrib_UserRead | EFileAttrib_UserWrite | EFileAttrib_UnixAttributesValid;

	auto CVersionManagerDaemonActor::CServer::fp_SaveVersionInfo(CStr _VersionPath, CVersionManager::CVersionInformation _VersionInfo) -> TCFuture<CSizeInfo>
	{
		auto BlockingActorCheckout = fg_BlockingActor();

		auto Result = co_await
			(
				g_Dispatch(BlockingActorCheckout) / [_VersionInfo, _VersionPath]() mutable -> CSizeInfo
				{
					CEJsonSorted VersionJsonInfo;
					CStr VersionInfoPath = fg_Format("{}.json", _VersionPath);

					VersionJsonInfo["Time"] = _VersionInfo.m_Time;
					VersionJsonInfo["Configuration"] = _VersionInfo.m_Configuration;
					if (_VersionInfo.m_ExtraInfo.f_IsObject())
						VersionJsonInfo["ExtraInfo"] = _VersionInfo.m_ExtraInfo;
					auto &TagsArray = VersionJsonInfo["Tags"].f_Array();
					for (auto &Tag : _VersionInfo.m_Tags)
						TagsArray.f_Insert(Tag);
					VersionJsonInfo["RetrySequence"] = _VersionInfo.m_RetrySequence;

					CSizeInfo SizeInfo;
					auto Files = CFile::fs_FindFiles(_VersionPath + "/*", EFileAttrib_File, true);
					SizeInfo.m_nFiles = Files.f_GetLen();
					for (auto &File : Files)
						SizeInfo.m_nBytes += CFile::fs_GetFileSize(File);

					CFile::fs_CreateDirectory(CFile::fs_GetPath(VersionInfoPath));
					CFile::fs_WriteStringToFile(VersionInfoPath, VersionJsonInfo.f_ToString(), false, gc_FilePermissions);

					return SizeInfo;
				}
			)
		;

		co_return fg_Move(Result);
	}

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

	auto CVersionManagerDaemonActor::CServer::CVersionManagerImplementation::f_UploadVersion(CStartUploadVersion _Params) -> TCFuture<CStartUploadVersion::CResult>
	{
		auto pThis = m_pThis;

		auto CallingHostInfo = fg_GetCallingHostInfo();
		uint32 ProtocolVersion = CallingHostInfo.f_GetProtocolVersion();

		auto OnResume = co_await pThis->f_CheckDestroyedOnResume();

		auto UploadSequenceSubscription = co_await pThis->mp_UploadSequencer.f_Sequence();

		auto Auditor = pThis->mp_AppState.f_Auditor({}, CallingHostInfo);

		if (!CVersionManager::fs_IsValidApplicationName(_Params.m_Application))
			co_return Auditor.f_Exception({"Invalid application format", "(start upload version)"});

		{
			CStr ErrorStr;
			if (!CVersionManager::fs_IsValidVersionIdentifier(_Params.m_VersionIDAndPlatform.m_VersionID, ErrorStr))
				co_return Auditor.f_Exception({fg_Format("Invalid version ID format: {}", ErrorStr), "(start upload version)"});
		}

		if (!CVersionManager::fs_IsValidPlatform(_Params.m_VersionIDAndPlatform.m_Platform))
			co_return Auditor.f_Exception({"Invalid version platform format", "(start upload version)"});

		// Subscribers order versions by time.
		if (!_Params.m_VersionInfo.m_Time.f_IsValid())
			co_return Auditor.f_Exception({"The version has no valid time", "(start upload version)"});

		if (_Params.m_QueueSize > mcp_MaxQueueSize)
			co_return Auditor.f_Exception("Queue size larger than maximum allowed");

		NContainer::TCMap<NStr::CStr, NContainer::TCVector<CPermissionQuery>> Permissions;

		Permissions["//Command//"] = {{"Application/WriteAll", fg_Format("Application/Write/{}", _Params.m_Application)}};
		Permissions["//TagAll//"] = {{"Application/TagAll"}};

		TCSet<CStr> DeniedTags;
		for (auto &Tag : _Params.m_VersionInfo.m_Tags)
		{
			if (CVersionManager::fs_IsValidTag(Tag))
				Permissions[Tag] = {CPermissionQuery{fg_Format("Application/Tag/{}", Tag)}.f_Description("Access to tag {} in VersionManager"_f << Tag)};
			else
				DeniedTags[Tag];
		}

		TCSharedPointer<CStartUploadVersion> pParams = fg_Construct(fg_Move(_Params));

		auto HasPermissions = co_await (pThis->mp_Permissions.f_HasPermissions("Upload version", Permissions) % "Permission denied uploading version" % Auditor);
		if (!HasPermissions["//Command//"])
			co_return Auditor.f_AccessDenied("(Start upload version)", Permissions["//Command//"]);

		auto VersionInfo = pParams->m_VersionInfo;

		if (!HasPermissions["//TagAll//"])
		{
			for (auto &Tag : VersionInfo.m_Tags)
			{
				auto pHasPermission = HasPermissions.f_FindEqual(Tag);
				if (!pHasPermission || !*pHasPermission)
					DeniedTags[Tag];
			}
			for (auto &Tag : DeniedTags)
				VersionInfo.m_Tags.f_Remove(Tag);
		}

		// Force time to same as when saving in Json file
		VersionInfo.m_Time = CTimeConvert::fs_FromUnixMilliseconds(CTimeConvert(VersionInfo.m_Time).f_UnixMilliseconds());

		// If refresh is in progress, wait for it to complete before proceeding
		CActorSubscription RefreshSubscription;
		if (pThis->mp_bRefreshInProgress)
			RefreshSubscription = co_await pThis->mp_RefreshSequencer.f_Sequence();

		CStr ApplicationDirectory = fg_Format("{}/Applications", pThis->mp_AppState.m_RootDirectory);
		CStr VersionPath = fg_Format("{}/{}/{}", ApplicationDirectory, pParams->m_Application, pParams->m_VersionIDAndPlatform.f_EncodeFileName());

		// The upload sequencer admits several uploads at once, and two uploads of one version would receive into or replace the same directory,
		// which could leave the files of one with the info of the other. Paths that differ only in case are one directory on a case-insensitive
		// volume. A sync that downloads the version while a forced upload replaces it isn't covered: forced uploads are manual corrections.
		CStr UploadingKey = VersionPath.f_LowerCase();
		if (pThis->mp_VersionPathsUploading.f_FindEqual(UploadingKey))
			co_return Auditor.f_Exception("The version is already being uploaded");

		// The abort of the upload takes the reservation from the finish, so it holds the version until the receive it destroys has stopped writing
		pThis->mp_VersionPathsUploading[UploadingKey];
		TCSharedPointer<CActorSubscription> pUploadingVersionSubscription = fg_Construct
			(
				g_ActorSubscription / [pThis, UploadingKey]() -> TCFuture<void>
				{
					pThis->mp_VersionPathsUploading.f_Remove(UploadingKey);

					co_return {};
				}
			)
		;

		++pThis->mp_nInProgressUploads;
		auto InProgressSubscription = g_ActorSubscription / [pThis]() -> TCFuture<void>
			{
				--pThis->mp_nInProgressUploads;
				pThis->fp_NotifyUploadsEmpty();

				co_return {};
			}
		;
		RefreshSubscription.f_Clear();

		CStr UploadID = fg_RandomID(pThis->mp_VersionUploads);

		{
			auto &Upload = pThis->mp_VersionUploads[UploadID];
			Upload.m_Desc = fg_Format("{} - {}", pParams->m_Application, pParams->m_VersionIDAndPlatform);
		}

		CVersionUpload *pUpload = nullptr;
		auto OnResume2 = co_await fg_OnResume
			(
				[&]() -> CExceptionPointer
				{
					pUpload = pThis->mp_VersionUploads.f_FindEqual(UploadID);
					if (!pUpload)
						return DMibErrorInstance("Upload aborted");

					return {};
				}
			)
		;

		auto Cleanup = g_OnScopeExitActor / [pThis, UploadID, Desc = pUpload->m_Desc, Auditor]
			{
				if (pThis->mp_VersionUploads.f_Remove(UploadID))
					Auditor.f_Error(fg_Format("'{}' Aborted upload of version", Desc));
			}
		;

		// A forced overwrite is received into a directory of its own and replaces the version only once the transfer completed, so an upload that
		// fails or is aborted leaves the files of the version that downloads still get as they were.
		bool bForceOverwrite = pParams->m_Flags & CVersionManager::CStartUploadVersion::EFlag_ForceOverwrite;
		CStr StagingPath;
		if (bForceOverwrite)
			StagingPath = pThis->mp_AppState.m_RootDirectory / "UploadTemp" / UploadID;

		CStr ReceivePath = bForceOverwrite ? StagingPath / "Version" : VersionPath;
		pUpload->m_FileTransferReceive = fg_ConstructActor<CFileTransferReceive>(ReceivePath, gc_FilePermissions, gc_FilePermissions);

		auto ReceiveFlags = CFileTransferReceive::EReceiveFlag_FailOnExisting;
		if (bForceOverwrite)
			ReceiveFlags = CFileTransferReceive::EReceiveFlag_DeleteExisting;

		auto VersionID = pParams->m_VersionIDAndPlatform;
		auto ApplicationName = pParams->m_Application;

		auto Desc = pUpload->m_Desc;

		auto fFinishUpload =
			[
				pThis
				, UploadID
				, ApplicationName
				, VersionID
				, VersionInfo
				, VersionPath
				, StagingPath
				, ReceivePath
				, Desc
				, Auditor
				, pParams
				, InProgressSubscription = fg_Move(InProgressSubscription)
				, pUploadingVersionSubscription
				, UploadSequenceSubscription = fg_Move(UploadSequenceSubscription)
			]
			(TCFuture<CFileTransferResult> _ReceiveFilesFuture) mutable -> TCFuture<void>
			{
				// The finish ends the reservation of the version, unless the abort of the upload took it
				auto ReleaseUploadingVersion = g_OnScopeExit / [&]
					{
						pUploadingVersionSubscription->f_Clear();
					}
				;

				// The abort of the upload removes the staging directory once the receive it destroys has ended, as its writes can still run. A
				// VersionManager that stops leaves it in UploadTemp, as a crash does.
				bool bRemoveStaging = true;
				auto RemoveStaging = co_await fg_AsyncDestroy
					(
						[StagingPath, &bRemoveStaging]() -> TCFuture<void>
						{
							auto LocalStagingPath = StagingPath;
							if (LocalStagingPath.f_IsEmpty() || !bRemoveStaging)
								co_return {};

							auto BlockingActorCheckout = fg_BlockingActor();
							co_await
								(
									g_Dispatch(BlockingActorCheckout) / [LocalStagingPath]
									{
										if (CFile::fs_FileExists(LocalStagingPath))
											CFile::fs_DeleteDirectoryRecursive(LocalStagingPath);
									}
								)
								.f_Wrap()
								> fg_LogError("VersionManager/Upload", "Failed to remove the staging directory of a forced upload")
							;

							co_return {};
						}
					)
				;

				auto ReceiveResult = co_await fg_Move(_ReceiveFilesFuture).f_Wrap();

				if (!ReceiveResult)
					Auditor.f_Error(fg_Format("'{}' Failed to transfer version (upload): {}", Desc, ReceiveResult.f_GetExceptionStr()));
				else
				{
					auto &Result = *ReceiveResult;
					CStr Message;
					Message = fg_Format("{ns } bytes at {fe2} MB/s", Result.m_nBytes, Result.f_BytesPerSecond() / 1'000'000.0);

					Auditor.f_Info(fg_Format("'{}' Version upload finished transferring: {}", Desc, Message));
				}

				auto *pUpload = pThis->mp_VersionUploads.f_FindEqual(UploadID);
				if (!pUpload)
				{
					bRemoveStaging = false;
					co_return DMibErrorInstance("Upload aborted");
				}

				auto FileTransferReceive = fg_Move(pUpload->m_FileTransferReceive);

				pThis->mp_VersionUploads.f_Remove(UploadID);

				if (FileTransferReceive)
					co_await fg_Move(FileTransferReceive).f_Destroy().f_Wrap() > fg_LogError("VersionManager/Upload", "Failed to destroy file transfer receive");

				if (!ReceiveResult)
				{
					CStr Error = ReceiveResult.f_GetExceptionStr();
					if (Error == "Failed to generate current manifest: Directory already exists")
						co_return Auditor.f_Exception("Version already exists");
					else
						co_return Auditor.f_Exception("Failed to receive files. See Version Manager log.");
				}

				if (!StagingPath.f_IsEmpty())
				{
					// The replaced files move into the staging directory, which the cleanup removes. A download that starts before the info below is
					// saved can get the new files with the time and tags of the replaced build: forced uploads are manual corrections of a version, and
					// no other upload of the version runs until this one has saved the info. A VersionManager that stops between the two renames
					// leaves the replaced files in UploadTemp, where an administrator moves them back, as for other leftovers of a crash there.
					// Downloads of the version that run during the replacement aren't drained, as an operator replaces a version on purpose: such a
					// download can get the start of one build's file with the other's size, and on Windows a file that it holds open fails the
					// rename below, which the operator sees and retries.
					// A sender reports a file that it can't send as an error of the transfer, so the receive completes only with every file it listed.
					// A CloudClient older than that can end a transfer without the file, as it could when a forced upload wrote into the version
					// directly; telling it apart needs a new protocol version.
					auto BlockingActorCheckout = fg_BlockingActor();
					auto PublishResult = co_await
						(
							g_Dispatch(BlockingActorCheckout) / [VersionPath, StagingPath, ReceivePath]
							{
								CFile::fs_CreateDirectory(ReceivePath);
								if (!CFile::fs_FileExists(VersionPath))
								{
									CFile::fs_CreateDirectoryForFile(VersionPath);
									CFile::fs_RenameFile(ReceivePath, VersionPath);
									return;
								}

								CStr ReplacedPath = StagingPath / "Replaced";
								CFile::fs_RenameFile(VersionPath, ReplacedPath);
								try
								{
									CFile::fs_RenameFile(ReceivePath, VersionPath);
								}
								catch (NFile::CExceptionFile const &)
								{
									// The cleanup deletes the staging directory, so the replaced files go back before the error is reported. A rename back
									// within the volume that the first rename just used fails only on an abnormal host, so the cleanup doesn't keep the files for it.
									CFile::fs_RenameFile(ReplacedPath, VersionPath);
									throw;
								}
							}
						)
						.f_Wrap()
					;

					if (!PublishResult)
					{
						Auditor.f_Error(fg_Format("'{}' Failed to replace version with the uploaded files: {}", Desc, PublishResult.f_GetExceptionStr()));
						co_return Auditor.f_Exception("Failed to replace version. See Version Manager log.");
					}
				}

				// Writing the info file fails only on an abnormal host, like a full disk, so a forced upload doesn't keep the replaced files for it
				auto InfoWriteResult = co_await pThis->fp_SaveVersionInfo(VersionPath, VersionInfo).f_Wrap();
				if (!InfoWriteResult)
				{
					Auditor.f_Error(fg_Format("'{}' Failed to write version info file: {}", Desc, InfoWriteResult.f_GetExceptionStr()));
#if DMibConfig_Tests_Enable
					co_return DMibErrorInstance("Failed to save version info: {}"_f << InfoWriteResult.f_GetExceptionStr());
#else
					co_return DMibErrorInstance("Failed to save version info");
#endif
				}

				auto ApplicationMapped = pThis->mp_Applications(ApplicationName);
				auto &Application = *ApplicationMapped;

				if (ApplicationMapped.f_WasCreated())
				{
					TCSet<CStr> Permissions;
					{
						Permissions[fg_Format("Application/Read/{}", ApplicationName)];
						Permissions[fg_Format("Application/Write/{}", ApplicationName)];
					}
					pThis->mp_AppState.m_TrustManager(&CDistributedActorTrustManager::f_RegisterPermissions, Permissions)
						> fg_LogError("VersionManager/Upload", "Falied to register permissions")
					;
				}

				VersionInfo.m_nFiles = InfoWriteResult->m_nFiles;
				VersionInfo.m_nBytes = InfoWriteResult->m_nBytes;

				auto &Version = Application.m_Versions[VersionID];
				if (Version.m_TimeLink.f_IsInTree())
					Application.m_VersionsByTime.f_Remove(Version);
				Version.m_VersionInfo = VersionInfo;
				Application.m_VersionsByTime.f_Insert(Version);

				auto VersionIdentifier = Version.f_GetIdentifier();

				// Save to database for fast startup next time
				co_await pThis->fp_SaveVersionToDatabase(ApplicationName, VersionID, VersionInfo).f_Wrap() > fg_LogWarning("VersionManager", "Failed to save version to database");
				co_await pThis->fp_NewVersion(ApplicationName, VersionIdentifier, VersionInfo, fg_RandomID());

				co_return {};
			}
		;

		TCFuture<void> FinishedFuture;

		if (ProtocolVersion >= CVersionManager::EProtocolVersion_AsyncGeneratorFileTransfer)
		{
			if (!pParams->m_FilesGenerator || !pParams->m_FilesGenerator->f_IsValid())
				co_return Auditor.f_Exception("Internal error: Files generator missing");

			auto ReceiveFilesFuture = pUpload->m_FileTransferReceive
				(
					&CFileTransferReceive::f_ReceiveFiles
					, CFileTransferSendDownloadFile::fs_TranslateGenerator<CFileTransferSendDownloadFile>(fg_Move(*pParams->m_FilesGenerator))
					, pParams->m_QueueSize
					, ReceiveFlags
				)
				.f_Call()
			;

			FinishedFuture = pThis->self.f_Invoke(fg_Move(fFinishUpload), fg_Move(ReceiveFilesFuture));

			Cleanup->f_Clear();
		}
		else
		{
			if (!pParams->m_StartTransferDeprecated)
				co_return Auditor.f_Exception("Internal error: start transfer missing");

			auto FileTransferContext = co_await pUpload->m_FileTransferReceive(&CFileTransferReceive::f_ReceiveFilesDeprecated, pParams->m_QueueSize, ReceiveFlags).f_Wrap();
			if (!FileTransferContext)
			{
				CStr Error = FileTransferContext.f_GetExceptionStr();
				Auditor.f_Error(fg_Format("'{}' Failed to initialize version upload: {}", Desc, Error));
				if (Error == "Failed to generate current manifest: Directory already exists")
					co_return Auditor.f_Exception("Version already exists");
				else
					co_return Auditor.f_Exception("Failed to receive files. See Version Manager log.");
			}

			CVersionManager::CStartUploadTransferDeprecated StartTransfer;
			StartTransfer.m_TransferContextDeprecated = fg_Move(*FileTransferContext);

			// A shutdown during the start of a legacy forced upload ends this coroutine before fFinishUpload, which leaves what the sender wrote in
			// UploadTemp, as a crash does
			auto Result = co_await (*pParams->m_StartTransferDeprecated)(fg_Move(StartTransfer)).f_Wrap();
			if (!Result)
			{
				CStr Error = Auditor.f_Error({"Failed to start transfer. See Version Manager log.", fg_Format("'{}': {}", Desc, Result.f_GetExceptionStr())});

				// The sender can send parts of files before its start returns, so the upload ends as a failed transfer does, which removes the staging
				// directory once the receive has ended
				pThis->self.f_Invoke(fg_Move(fFinishUpload), TCFuture<CFileTransferResult>(Result.f_GetException()))
					> fg_LogWarning("VersionManager/Upload", "Failed to end an upload whose transfer failed to start")
				;
				Cleanup->f_Clear();

				co_return DMibErrorInstance(Error);
			}

			pUpload->m_DownloadSubscription = fg_Move(Result->m_Subscription);

			FinishedFuture = pThis->self.f_Invoke(fg_Move(fFinishUpload), pUpload->m_FileTransferReceive(&CFileTransferReceive::f_GetResultDeprecated).f_Call());

			Cleanup->f_Clear();
		}

		CVersionManager::CStartUploadVersion::CResult StartUploadResult;

		StartUploadResult.m_DeniedTags = DeniedTags;
		StartUploadResult.m_fFinish = g_ActorFunctor
			(
				g_ActorSubscription / [pThis, UploadID, Desc, Auditor, StagingPath, pUploadingVersionSubscription]() -> TCFuture<void>
				{
					auto LocalStagingPath = StagingPath;

					auto *pUpload = pThis->mp_VersionUploads.f_FindEqual(UploadID);
					if (!pUpload)
						co_return {};

					auto UploadingVersionSubscription = fg_Move(*pUploadingVersionSubscription);

					TCFutureVector<void> DestroyResults;

					if (pUpload->m_FileTransferReceive)
						fg_Move(pUpload->m_FileTransferReceive).f_Destroy() > DestroyResults;

					if (pUpload->m_DownloadSubscription)
						fg_Exchange(pUpload->m_DownloadSubscription, nullptr)->f_Destroy() > DestroyResults;

					if (pThis->mp_VersionUploads.f_Remove(UploadID))
						Auditor.f_Error(fg_Format("'{}' Aborted upload of version", Desc));

					co_await fg_AllDone(DestroyResults).f_Wrap() > fg_LogWarning("VersionUpload", "Failed to destroy finish start upload subscription");

					if (!LocalStagingPath.f_IsEmpty())
					{
						auto BlockingActorCheckout = fg_BlockingActor();
						co_await
							(
								g_Dispatch(BlockingActorCheckout) / [LocalStagingPath]
								{
									if (CFile::fs_FileExists(LocalStagingPath))
										CFile::fs_DeleteDirectoryRecursive(LocalStagingPath);
								}
							)
							.f_Wrap()
							> fg_LogError("VersionManager/Upload", "Failed to remove the staging directory of an aborted forced upload")
						;
					}

					co_return {};
				}
			)
			/ [Future = COptionalFuture{fg_Move(FinishedFuture)}, AllowDestroy = g_AllowWrongThreadDestroy]() mutable -> TCFuture<void>
			{
				return fg_Move(Future.m_Future);
			}
		;

		Auditor.f_Info(fg_Format("'{}' Starting upload of version", Desc));
		co_return fg_Move(StartUploadResult);
	}
}
