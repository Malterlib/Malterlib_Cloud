// Copyright © Unbroken AB
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "Malterlib_Cloud_App_AppManager_EnvironmentVMDataDisk.h"

#ifdef DPlatformFamily_macOS

#include <Mib/Concurrency/AsyncDestroy>
#include <Mib/Core/PlatformSpecific/PosixErrNo>
#include <Mib/Cryptography/RandomData>
#include <Mib/File/File>
#include <Mib/Time/Stopwatch>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace NMib::NCloud::NAppManager
{
	using namespace NConcurrency;
	using namespace NContainer;
	using namespace NException;
	using namespace NFile;
	using namespace NProcess;
	using namespace NStr;

	TCFuture<CStr> fg_RunDiskTool(TCActor<CProcessLauncherActor> _Launcher, CStr _Executable, TCVector<CStr> _Arguments)
	{
		CProcessLaunchActor::CSimpleLaunch Launch(CProcessLaunchParams::fs_LaunchExecutable(_Executable, fg_Move(_Arguments), CStr(), {}), CProcessLaunchActor::ESimpleLaunchFlag_None);
		Launch.m_LogName = fg_Format("DataDisk {}", CFile::fs_GetFile(_Executable));

		auto Result = co_await _Launcher(&CProcessLauncherActor::f_LaunchShortCommand, fg_Move(Launch), CProcessLauncherActor::mc_ShortCommandTimeout);
		if (Result.m_ExitCode != 0)
			co_return DMibErrorInstance(fg_Format("Running {} for the data disk failed: {}", CFile::fs_GetFile(_Executable), Result.f_GetCombinedOut()));

		co_return Result.f_GetStdOut();
	}

	namespace
	{
		uint32 fg_GetCRC32(void const *_pData, umint _nBytes)
		{
			uint32 Checksum = 0xffffffff;
			for (umint iByte = 0; iByte < _nBytes; ++iByte)
			{
				Checksum ^= ((uint8 const *)_pData)[iByte];
				for (umint iBit = 0; iBit < 8; ++iBit)
					Checksum = (Checksum >> 1) ^ ((Checksum & 1) ? 0xedb88320 : 0);
			}

			return ~Checksum;
		}

		constexpr uint64 gc_DiskBlockSize = 512;
		constexpr umint gc_nPartitionEntries = 128;

		struct CPartitionTableHeader
		{
			ch8 m_Signature[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
			uint32 m_Revision = 0x10000;
			uint32 m_HeaderSize = 92;
			uint32 m_HeaderChecksum = 0;
			uint32 m_Reserved = 0;
			uint64 m_Block = 0;
			uint64 m_OtherHeaderBlock = 0;
			uint64 m_FirstUsableBlock = 0;
			uint64 m_LastUsableBlock = 0;
			uint8 m_DiskID[16] = {};
			uint64 m_EntriesBlock = 0;
			uint32 m_nEntries = gc_nPartitionEntries;
			uint32 m_EntrySize = 128;
			uint32 m_EntriesChecksum = 0;
			uint8 m_Padding[gc_DiskBlockSize - 92] = {};
		};

		static_assert(sizeof(CPartitionTableHeader) == gc_DiskBlockSize);

		struct CPartitionTableEntry
		{
			uint8 m_Type[16] = {};
			uint8 m_ID[16] = {};
			uint64 m_FirstBlock = 0;
			uint64 m_LastBlock = 0;
			uint64 m_Attributes = 0;
			uint8 m_Name[72] = {};
		};

		static_assert(sizeof(CPartitionTableEntry) == 128);

		void fg_GeneratePartitionTableID(uint8 (&o_ID)[16])
		{
			NCryptography::fg_GenerateRandomData(o_ID, sizeof(o_ID));

			// Version 4 and the variant of a random UUID, in the byte order of partition tables
			o_ID[7] = (o_ID[7] & 0x0f) | 0x40;
			o_ID[8] = (o_ID[8] & 0x3f) | 0x80;
		}

		struct CPartition
		{
			uint64 m_Offset = 0;
			uint64 m_Size = 0;
		};

		void fg_WriteDisk(int _File, uint64 _Offset, void const *_pData, umint _nBytes)
		{
			umint nWritten = 0;
			while (nWritten < _nBytes)
			{
				auto Result = pwrite(_File, (uint8 const *)_pData + nWritten, _nBytes - nWritten, off_t(_Offset + nWritten));
				if (Result > 0)
					nWritten += umint(Result);
				else if (Result == 0 || errno != EINTR)
					DMibError(NMib::NPlatform::fg_FormatErrno("pwrite when creating the data disk", Result ? errno : EIO));
			}
		}

		void fg_WriteBlocks(int _File, uint64 _FirstBlock, void const *_pData, umint _nBytes)
		{
			fg_WriteDisk(_File, _FirstBlock * gc_DiskBlockSize, _pData, _nBytes);
		}

		// The only partition of a disk, as large as the partition table at each end allows.
		CPartition fg_GetPartition(uint64 _DiskSize)
		{
			constexpr uint64 c_TableSize = gc_DiskBlockSize + gc_nPartitionEntries * sizeof(CPartitionTableEntry);
			constexpr uint64 c_Alignment = 4096;

			CPartition Partition;
			Partition.m_Offset = fg_AlignUp(gc_DiskBlockSize + c_TableSize, c_Alignment);
			Partition.m_Size = fg_AlignDown(_DiskSize - c_TableSize, c_Alignment) - Partition.m_Offset;

			return Partition;
		}

		// Writes a GUID partition table with one APFS partition to an empty disk image.
		void fg_WritePartitionTable(int _File, uint64 _Size)
		{
			constexpr uint64 c_nEntriesBlocks = gc_nPartitionEntries * sizeof(CPartitionTableEntry) / gc_DiskBlockSize;

			uint64 nBlocks = _Size / gc_DiskBlockSize;
			CPartition Partition = fg_GetPartition(_Size);

			CPartitionTableHeader Header;
			Header.m_Block = 1;
			Header.m_OtherHeaderBlock = nBlocks - 1;
			Header.m_FirstUsableBlock = 2 + c_nEntriesBlocks;
			Header.m_LastUsableBlock = nBlocks - 2 - c_nEntriesBlocks;
			Header.m_EntriesBlock = 2;
			fg_GeneratePartitionTableID(Header.m_DiskID);

			CPartitionTableEntry Entries[gc_nPartitionEntries];
			Entries[0] =
				{
					.m_Type = {0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11, 0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac}
					, .m_FirstBlock = Partition.m_Offset / gc_DiskBlockSize
					, .m_LastBlock = (Partition.m_Offset + Partition.m_Size) / gc_DiskBlockSize - 1
				}
			;
			fg_GeneratePartitionTableID(Entries[0].m_ID);
			Header.m_EntriesChecksum = fg_GetCRC32(Entries, sizeof(Entries));
			Header.m_HeaderChecksum = fg_GetCRC32(&Header, Header.m_HeaderSize);

			CPartitionTableHeader OtherHeader = Header;
			OtherHeader.m_Block = Header.m_OtherHeaderBlock;
			OtherHeader.m_OtherHeaderBlock = Header.m_Block;
			OtherHeader.m_EntriesBlock = Header.m_LastUsableBlock + 1;
			OtherHeader.m_HeaderChecksum = 0;
			OtherHeader.m_HeaderChecksum = fg_GetCRC32(&OtherHeader, OtherHeader.m_HeaderSize);

			// Tools that only know the older partition table see one partition that uses the whole disk
			uint8 ProtectiveTable[gc_DiskBlockSize] = {};
			uint32 ProtectedBlocks[2] = {1, uint32(fg_Min(nBlocks - 1, uint64(0xffffffff)))};
			ProtectiveTable[446 + 2] = 2;
			ProtectiveTable[446 + 4] = 0xee;
			for (umint iByte = 5; iByte < 8; ++iByte)
				ProtectiveTable[446 + iByte] = 0xff;
			fg_MemCopy(ProtectiveTable + 446 + 8, ProtectedBlocks, sizeof(ProtectedBlocks));
			ProtectiveTable[510] = 0x55;
			ProtectiveTable[511] = 0xaa;

			fg_WriteBlocks(_File, 0, ProtectiveTable, sizeof(ProtectiveTable));
			fg_WriteBlocks(_File, Header.m_Block, &Header, sizeof(Header));
			fg_WriteBlocks(_File, Header.m_EntriesBlock, Entries, sizeof(Entries));
			fg_WriteBlocks(_File, OtherHeader.m_EntriesBlock, Entries, sizeof(Entries));
			fg_WriteBlocks(_File, OtherHeader.m_Block, &OtherHeader, sizeof(OtherHeader));
		}

		// Creates a file that only its owner can read and that is full of holes.
		int fg_CreateSparseFile(CStr const &_Path, uint64 _Size)
		{
			if (CFile::fs_FileExists(_Path))
				CFile::fs_DeleteFile(_Path);

			int File = open(_Path.f_GetStr(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (File < 0)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("open('{}') when creating the data disk") << _Path, errno));

			if (ftruncate(File, off_t(_Size)))
			{
				int Error = errno;
				close(File);
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("ftruncate('{}') when creating the data disk") << _Path, Error));
			}

			return File;
		}

		bool fg_IsDataDiskNeeded(CStr const &_ImagePath)
		{
			struct stat Info;
			if (stat(_ImagePath.f_GetStr(), &Info) == 0)
				return !Info.st_blocks; // Nothing was ever written to an image without blocks

			if (errno != ENOENT)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("stat('{}') when creating the data disk") << _ImagePath, errno));

			return true;
		}

		struct CImageCopy
		{
			~CImageCopy();

			void f_Close();

			CPartition m_Partition;
			uint64 m_Position = 0; // In the volume
			int m_Volume = -1;
			int m_Image = -1;
		};

		CImageCopy::~CImageCopy()
		{
			f_Close();
		}

		// On network storage this can wait for the data that was written.
		void CImageCopy::f_Close()
		{
			for (int *pFile : {&m_Volume, &m_Image})
			{
				if (*pFile >= 0)
					close(*pFile);
				*pFile = -1;
			}
		}

		// Copies what is not zero, since the rest of the new file is. HFS+ and network shares can't tell where the holes are, so there the whole file is read.
		// Returns false when there is more to copy, so that the caller can stop in between: after each range of data, and after _MaxStepSeconds within one.
		bool fg_CopyVolume(CImageCopy &_Copy, fp64 _MaxStepSeconds)
		{
			CByteVector Data;
			Data.f_SetLen(1024 * 1024);

			bool bCopied = false; // Each step makes progress, also when the storage needs long to find the data.
			NTime::CStopwatch Time;
			Time.f_Start();
			off_t Size = off_t(_Copy.m_Partition.m_Size);
			off_t Position = off_t(_Copy.m_Position);
			while (Position < Size)
			{
				off_t End = Size;
				off_t Start = lseek(_Copy.m_Volume, Position, SEEK_DATA);
				if (Start >= 0)
				{
					Position = Start;
					End = lseek(_Copy.m_Volume, Position, SEEK_HOLE);
				}
				else if (errno == ENXIO)
					break;
				else if (errno != ENOTTY && errno != ENOTSUP && errno != EINVAL)
					End = -1;

				if (End < 0)
					DMibError(NMib::NPlatform::fg_FormatErrno("lseek when creating the data disk", errno));

				while (Position < End)
				{
					if (bCopied && Time.f_GetTime() > _MaxStepSeconds)
					{
						_Copy.m_Position = uint64(Position);
						return false;
					}

					auto nRead = pread(_Copy.m_Volume, Data.f_GetArray(), umint(fg_Min(uint64(End - Position), uint64(Data.f_GetLen()))), Position);
					if (nRead < 0 && errno == EINTR)
						continue;
					if (nRead <= 0)
						DMibError(NMib::NPlatform::fg_FormatErrno("pread when creating the data disk", nRead ? errno : EIO));

					uint8 const *pData = Data.f_GetArray();
					bool bZero = !pData[0] && NMemory::fg_MemCmp(pData, pData + 1, umint(nRead) - 1) == 0;
					if (!bZero)
						fg_WriteDisk(_Copy.m_Image, _Copy.m_Partition.m_Offset + uint64(Position), pData, umint(nRead));
					Position += nRead;
					bCopied = true;
				}

				_Copy.m_Position = uint64(Position);
				return Position >= Size;
			}

			return true;
		}

		void fg_StartImage(CImageCopy &o_Copy, CStr const &_NewPath, CStr const &_VolumePath, uint64 _Size)
		{
			o_Copy.m_Partition = fg_GetPartition(_Size);
			o_Copy.m_Volume = open(_VolumePath.f_GetStr(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
			if (o_Copy.m_Volume < 0)
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("open('{}') when creating the data disk") << _VolumePath, errno));

			o_Copy.m_Image = fg_CreateSparseFile(_NewPath, _Size);
			fg_WritePartitionTable(o_Copy.m_Image, _Size);
		}

		void fg_FlushImage(CImageCopy const &_Copy, CStr const &_NewPath)
		{
			if (fsync(_Copy.m_Image))
				DMibError(NMib::NPlatform::fg_FormatErrno(CStr::CFormat("fsync('{}') when creating the data disk") << _NewPath, errno));
		}

		void fg_PublishImage(CStr const &_ImagePath, CStr const &_NewPath, CStr const &_VolumePath)
		{
			CFile::fs_DeleteFile(_VolumePath); // Nothing would delete it after a crash when the image is there
			CFile::fs_RenameFile(_NewPath, _ImagePath);
		}
	}

	// Format the disk on the host. A guest encrypts the volumes that it creates on its disks with keys that belong to its system image, so no other
	// system image could read them. The volume is formatted in a file of its own and then copied into the partition of the image. Don't attach the image
	// for this: services of macOS start to use a disk that appears, and can then keep it from being formatted or detached for minutes.
	// On HFS+ and network shares, which have no sparse files, this reads the whole volume and needs twice the space until it is done. That is accepted,
	// since the hosts of VMs run from APFS. _fCheckAborted fails when the disk is not needed any more, and the creation then stops with that error.
	auto fg_CreateEnvironmentVMDataDisk(TCActor<CProcessLauncherActor> _Launcher, CStr _ImagePath, uint64 _SizeGB, TCActorFunctor<TCFuture<void> ()> _fCheckAborted, fp64 _MaxStepSeconds)
		-> TCFuture<void>
	{
		CStr NewPath = _ImagePath + ".new";
		CStr VolumePath = _ImagePath + ".volume";
		uint64 Size = _SizeGB * 1024 * 1024 * 1024;

		co_await _fCheckAborted();

		// The cleanup uses the same actor, so that it runs after work on the files that an abort left behind.
		TCSharedPointer<CBlockingActorCheckout> pBlockingActor = fg_Construct(fg_BlockingActor());
		bool bNeeded = co_await
			(
				(
					g_Dispatch(*pBlockingActor) / [_ImagePath, VolumePath, Size]()
					{
						if (!fg_IsDataDiskNeeded(_ImagePath))
							return false;

						CFile::fs_CreateDirectory(CFile::fs_GetPath(_ImagePath));
						close(fg_CreateSparseFile(VolumePath, fg_GetPartition(Size).m_Size));

						return true;
					}
				)
				% "Failed to create the data disk of the VM"
			)
		;
		if (!bNeeded)
			co_return {};

		TCSharedPointer<CImageCopy> pCopy = fg_Construct();
		auto Cleanup = co_await fg_AsyncDestroy
			(
				[NewPath, VolumePath, pCopy, pBlockingActor]() -> TCFuture<void>
				{
					TCVector<CStr> Paths = {VolumePath, NewPath};
					auto pOpenCopy = pCopy;
					auto pCleanupActor = pBlockingActor;

					co_await
						(
							g_Dispatch(*pCleanupActor) / [Paths, pOpenCopy]()
							{
								pOpenCopy->f_Close();
								for (auto const &Path : Paths)
								{
									if (CFile::fs_FileExists(Path))
										CFile::fs_DeleteFile(Path);
								}
							}
						)
					;

					co_return {};
				}
			)
		;

		co_await _fCheckAborted();
		co_await fg_RunDiskTool(_Launcher, "/sbin/newfs_apfs", fg_CreateVector<CStr>("-U", "0", "-G", "0", "-v", gc_pEnvironmentVMDataVolumeName, VolumePath));
		co_await _fCheckAborted(); // Storage without sparse files reserves the whole image next.

		co_await
			(
				(
					g_Dispatch(*pBlockingActor) / [pCopy, NewPath, VolumePath, Size]()
					{
						fg_StartImage(*pCopy, NewPath, VolumePath, Size);
					}
				)
				% "Failed to create the data disk of the VM"
			)
		;

		bool bCopied = false;
		while (!bCopied)
		{
			co_await _fCheckAborted();
			bCopied = co_await
				(
					(
						g_Dispatch(*pBlockingActor) / [pCopy, _MaxStepSeconds]()
						{
							return fg_CopyVolume(*pCopy, _MaxStepSeconds);
						}
					)
					% "Failed to create the data disk of the VM"
				)
			;
		}

		co_await _fCheckAborted();
		co_await
			(
				(
					g_Dispatch(*pBlockingActor) / [pCopy, NewPath]()
					{
						fg_FlushImage(*pCopy, NewPath);
					}
				)
				% "Failed to create the data disk of the VM"
			)
		;

		// A disk that is published stays, also when the configured size changes before the next start.
		co_await _fCheckAborted();
		co_await
			(
				(
					g_Dispatch(*pBlockingActor) / [_ImagePath, NewPath, VolumePath]()
					{
						fg_PublishImage(_ImagePath, NewPath, VolumePath);
					}
				)
				% "Failed to create the data disk of the VM"
			)
		;

		co_return {};
	}
}

#endif
