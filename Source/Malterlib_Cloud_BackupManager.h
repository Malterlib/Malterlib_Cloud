// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <Mib/Core/Core>
#include <Mib/Concurrency/ConcurrencyManager>
#include <Mib/Cryptography/Hashes/SHA>
#include <Mib/Encoding/EJson>
#include <Mib/File/DirectoryManifest>
#include <Mib/File/DirectorySync>

#include "Malterlib_Cloud_FileTransfer.h"

namespace NMib::NCloud
{
	enum EBackupManagerProtocolVersion
	{
		EBackupManagerProtocolVersion_Min              = 0x101
		, EBackupManagerProtocolVersion_UseSHA256      = 0x106
		, EBackupManagerProtocolVersion_OptionalDigest = 0x107
		, EBackupManagerProtocolVersion_RSyncCompleted = 0x108 // An rsync whose subscription ends before the transfer completed is discarded
		, EBackupManagerProtocolVersion_Current        = 0x108
	};

	DMibImpErrorClassDefine(CExceptionBackupManagerHashMismatch, NException::CException);

#define DMibErrorBackupManagerHashMismatch(d_Description) DMibImpError(NMib::NCloud::CExceptionBackupManagerHashMismatch, d_Description)
#define DMibErrorInstanceBackupManagerHashMismatch(d_Description) DMibImpErrorInstance(NMib::NCloud::CExceptionBackupManagerHashMismatch, d_Description)

	DMibImpErrorClassDefine(CExceptionBackupManagerRSyncCancelled, NException::CException); ///< A backup client that stops fails the packets of its rsyncs with it

#define DMibErrorBackupManagerRSyncCancelled(d_Description) DMibImpError(NMib::NCloud::CExceptionBackupManagerRSyncCancelled, d_Description)

//#	define DMibCloudBackupManagerDebug

#if defined(DMibCloudBackupManagerDebug)
#	define DMibCloudBackupManagerDebugOut DMibConOut
#else
#	define DMibCloudBackupManagerDebugOut(...)  (void)0
#endif

	struct CBackupManagerBackup : public NConcurrency::CActor
	{
		enum EProtocolVersion : uint32
		{
			EProtocolVersion_Min       = EBackupManagerProtocolVersion_Min
			, EProtocolVersion_Current = EBackupManagerProtocolVersion_Current
		};

		enum EManifestChange
		{
			EManifestChange_Change
			, EManifestChange_Add
			, EManifestChange_Remove
			, EManifestChange_Rename
		};

		enum EInitialBackupFinishedFlag
		{
			EInitialBackupFinishedFlag_None
			, EInitialBackupFinishedFlag_ReturnChanges = DMibBit(0)
		};

		struct CManifestFile : public NFile::CDirectoryManifestFile
		{
			CManifestFile();
			CManifestFile(NFile::CDirectoryManifestFile const &_ManifestFile);

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NFile::CDirectoryManifestFile &f_ManifestFile();
		};

		struct CStartBackupResult
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NContainer::TCMap<NStr::CStr, NCryptography::CHashDigest_SHA256> m_FilesNotUpToDate;
		};

		struct CManifestChange_Change
		{
			CManifestChange_Change();
			CManifestChange_Change(CManifestFile const &_ManifestFile);

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CManifestFile m_ManifestFile;
		};

		struct CManifestChange_Add : public CManifestChange_Change
		{
			CManifestChange_Add() = default;
			CManifestChange_Add(CManifestChange_Add &&_Other) = default;
			CManifestChange_Add(CManifestChange_Add const &_Other) = default;

			CManifestChange_Add(NFile::CDirectoryManifestFile &&_ManifestFile);
		};

		struct CManifestChange_Remove
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);
		};

		struct CManifestChange_Rename : public CManifestChange_Change
		{
			CManifestChange_Rename() = default;
			CManifestChange_Rename(CManifestChange_Rename &&_Other) = default;
			CManifestChange_Rename(CManifestChange_Rename const &_Other) = default;

			CManifestChange_Rename(NFile::CDirectoryManifestFile &&_ManifestFile, NStr::CStr const &_FromFileName);

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_FromFileName;
		};

		using CManifestChange = NStorage::TCStreamableVariant
			<
				EManifestChange
				, NStorage::TCMember<CManifestChange_Change, EManifestChange_Change>
				, NStorage::TCMember<CManifestChange_Add, EManifestChange_Add>
				, NStorage::TCMember<CManifestChange_Remove, EManifestChange_Remove>
				, NStorage::TCMember<CManifestChange_Rename, EManifestChange_Rename>
			>
		;

		struct CInitialBackupFinishedResult
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NContainer::TCVector<NStr::CStr> m_AddedFiles;
			NContainer::TCVector<NStr::CStr> m_RemovedFiles;
			NContainer::TCVector<NStr::CStr> m_UpdatedFiles;
		};

		struct CAppendData
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_FileName;
			uint64 m_Position;
			NContainer::CIOByteVector m_Data;
			NCryptography::CHashDigest_SHA256 m_PreviousDigest;
			CManifestFile m_ManifestFile;
		};

		using FRunRSyncProtocol = NConcurrency::TCActorFunctorWithID<NConcurrency::TCFuture<NContainer::CIOByteVector> (NContainer::CIOByteVector _Packet)>;

		CBackupManagerBackup();

		static bool fs_ApplyManifestChange(NFile::CDirectoryManifest &o_Manifest, NStr::CStr const &_FileName, CManifestChange const &_Change);
		static bool fs_PretendApplyManifestChange(NFile::CDirectoryManifest const &_Manifest, NStr::CStr const &_FileName, CManifestChange const &_Change);
		static NFile::CDirectoryManifestFile const &fs_ManifestFileFromChange(CManifestChange const &_Change);
		static bool fs_ManifestChangeValid(NStr::CStr const &_FileName, CManifestChange const &_Change, NStr::CStr &o_Error);
		static bool fs_ManifestFileValid(NStr::CStr const &_FileName, NFile::CDirectoryManifestFile const &_File, NStr::CStr &o_Error);

		virtual auto f_StartManifestRSync(FRunRSyncProtocol _fRunProtocol, uint64 _ManifestSize, NCryptography::CHashDigest_SHA256 _ExpectedDigest)
			-> NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>> = 0
		;
		virtual NConcurrency::TCFuture<CStartBackupResult> f_StartBackup() = 0;

		virtual NConcurrency::TCFuture<void> f_ManifestChange(NStr::CStr _FileName, CManifestChange _Change) = 0;

		virtual NConcurrency::TCFuture<NConcurrency::TCActorSubscriptionWithID<>> f_StartRSync(NStr::CStr _FileName, CManifestFile _ManifestFile, FRunRSyncProtocol _fRunProtocol) = 0;
		virtual NConcurrency::TCFuture<void> f_AppendData(NStr::CStr _FileName, CAppendData _Data) = 0;

		virtual NConcurrency::TCFuture<CInitialBackupFinishedResult> f_InitialBackupFinished(EInitialBackupFinishedFlag _FinishedFlags) = 0;
	};

	struct CBackupManager : public NConcurrency::CActor
	{
		enum EProtocolVersion : uint32
		{
			EProtocolVersion_Min       = EBackupManagerProtocolVersion_Min
			, EProtocolVersion_Current = EBackupManagerProtocolVersion_Current
		};

		struct CBackupKey
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr m_FriendlyName;
			NTime::CTime m_Time;
			NStr::CStr m_ID;
		};

		struct CBackupID
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);
			void f_Format(NStr::CStr &o_Str) const;

			auto operator <=> (CBackupID const &_Right) const noexcept = default;

			NTime::CTime m_Time;
			NStr::CStr m_ID;
		};

		enum EInitBackupFlag
		{
			EInitBackupFlag_None       = 0
			, EInitBackupFlag_ForceNew = DMibBit(0)
		};

		struct CInitBackup
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CBackupKey m_BackupKey;
			NConcurrency::TCActorSubscriptionWithID<> m_Subscription;
			EInitBackupFlag m_Flags = EInitBackupFlag_None;
		};

		struct CDownloadBackup
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr f_GetDesc() const;

			NStr::CStr m_BackupSource;
			NTime::CTime m_Time;
			NConcurrency::TCActorSubscriptionWithID<> m_Subscription;
		};

		struct CBackupInfo
		{
			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			void f_Format(NStr::CStr &o_Str) const;

			NTime::CTime m_Earliest;
			NTime::CTime m_Latest;
			NContainer::TCVector<NTime::CTime> m_Snapshots;
		};

		// Deprecated - Start
		struct CStartBackup
		{
			struct CResult
			{
				template <typename tf_CStream>
				void f_Stream(tf_CStream &_Stream);

				NStr::CStr m_FriendlyName;
				uint64 m_BackupSize;
				uint64 m_OplogSize;
			};

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CBackupKey m_BackupKey;
			uint32 m_Version = 0;
		};

		struct CUploadData
		{
			struct CResult
			{
				template <typename tf_CStream>
				void f_Stream(tf_CStream &_Stream);

				uint32 m_Version = 0;
			};

			enum EFlag
			{
				EFlag_None       = 0
				, EFlag_Finished = DMibBit(0)
			};

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CBackupKey m_BackupKey;
			NStr::CStr m_File;
			uint64 m_Position;
			uint64 m_Size;
			EFlag m_Flags = EFlag_None;
			NContainer::CIOByteVector m_Data;
		};

		struct CStopBackup
		{
			struct CResult
			{
				template <typename tf_CStream>
				void f_Stream(tf_CStream &_Stream);
			};

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			CBackupKey m_BackupKey;
		};

		struct CStartDownloadBackup
		{
			struct CResult
			{
				template <typename tf_CStream>
				void f_Stream(tf_CStream &_Stream);

				NConcurrency::CActorSubscription m_Subscription;
			};

			template <typename tf_CStream>
			void f_Stream(tf_CStream &_Stream);

			NStr::CStr f_GetDesc() const;

			NStr::CStr m_BackupSource;
			CBackupID m_BackupID;
			NStorage::TCOptional<CFileTransferContextDeprecated> m_TransferContextDeprecated;
		};

		// Deprecated - End

		CBackupManager();

		static bool fs_IsValidProtocolVersion(uint32 _Version);

		static bool fs_IsValidHostname(NStr::CStr const &_String);
		static bool fs_IsValidBackupSource(NStr::CStr const &_String, NStr::CStr *o_pFriendlyName, NStr::CStr *o_pHostID);
		static bool fs_IsValidBackup(NStr::CStr const &_String, NStr::CStr *o_pBackupID, NTime::CTime *o_pTime);
		static bool fs_IsValidBackupTime(NStr::CStr const &_String, NTime::CTime *o_pTime);

		// Deprecated - Start
		virtual NConcurrency::TCFuture<CStartBackup::CResult> f_StartBackup(CStartBackup _Params);
		virtual NConcurrency::TCFuture<CStopBackup::CResult> f_StopBackup(CStopBackup _Params);
		virtual NConcurrency::TCFuture<CUploadData::CResult> f_UploadData(CUploadData _Params);
		virtual NConcurrency::TCFuture<CStartDownloadBackup::CResult> f_StartDownloadBackup(CStartDownloadBackup _Params);
		// Deprecated - End

		virtual auto f_InitBackup(CInitBackup _Params) -> NConcurrency::TCFuture<NConcurrency::TCDistributedActorInterfaceWithID<CBackupManagerBackup>> = 0;

		virtual NConcurrency::TCFuture<NContainer::TCVector<NStr::CStr>> f_ListBackupSources() = 0;
		virtual NConcurrency::TCFuture<NContainer::TCMap<NStr::CStr, CBackupInfo>> f_ListBackups(NStr::CStr _ForBackupSource) = 0;

		virtual auto f_DownloadBackup(CDownloadBackup _DownloadBackup) -> NConcurrency::TCFuture<NConcurrency::TCDistributedActorInterfaceWithID<NFile::CDirectorySyncClient>> = 0;

		static constexpr ch8 const *mc_pDefaultNamespace = "com.malterlib/Cloud/BackupManager";
	};
}

DMibConcurrencyRegisterMemberFunctionLowestVersion(NMib::NCloud::CBackupManager::f_InitBackup, 0x104);
DMibConcurrencyRegisterMemberFunctionLowestVersion(NMib::NCloud::CBackupManager::f_DownloadBackup, 0x103);
DMibConcurrencyRegisterMemberFunctionLowestVersion(NMib::NCloud::CBackupManager::f_ListBackups, 0x103);

#ifndef DMibPNoShortCuts
using namespace NMib::NCloud;
#endif

#include "Malterlib_Cloud_BackupManager.hpp"
