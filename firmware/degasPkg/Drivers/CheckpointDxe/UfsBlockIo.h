// Temporary read-only LUN2 publication for the native DiskIo/GPT stack.
// Static storage outlives protocol handles even if disconnect fails.
STATIC BOOLEAN mUfsActive;
STATIC UINT32 mUfsReads,mUfsWriteAttempts;
STATIC EFI_BLOCK_IO_MEDIA mUfsMedia;
STATIC EFI_BLOCK_IO_PROTOCOL mUfsBio;
STATIC EFI_HANDLE mUfsHandle;
// Diagnostic state for the read-only publication test. Stage IDs are documented
// in README-ufsdiag-r4.md; these fields do not control the transport path.
STATIC UINT32 mUfsBlockStage,mUfsBlockDeclared,mUfsBlockExpected,mUfsBlockFound;
STATIC UINT32 mUfsBlockHandles,mUfsBlockIndex;
STATIC EFI_STATUS mUfsBlockStatus,mUfsBlockDisconnectStatus,mUfsBlockUninstallStatus;
STATIC BOOLEAN mUfsBlockCleanupDone;
STATIC UINT64 mBootLba,mBootBlocks;
STATIC UINT64 mBootALba,mBootABlocks,mBootBLba,mBootBBlocks;
STATIC UINT64 mMiscLba,mMiscBlocks;
STATIC CHAR16 mBootSlot;
STATIC BOOLEAN mBootSlotSuccessful,mBcbValid;
STATIC struct {
 VENDOR_DEVICE_PATH Vendor;
 EFI_DEVICE_PATH_PROTOCOL End;
} mUfsPath = {
 {{HARDWARE_DEVICE_PATH,HW_VENDOR_DP,{sizeof(VENDOR_DEVICE_PATH),0}},
  {0x905ee221,0x6e88,0x4cc9,{0xa7,0xdd,0x36,0x64,0x83,0xe1,0x2a,0x02}}},
 {END_DEVICE_PATH_TYPE,END_ENTIRE_DEVICE_PATH_SUBTYPE,{4,0}}
};
STATIC BOOLEAN UfsPartitionNameIs(CONST EFI_PARTITION_ENTRY *Entry,CONST CHAR16 *Name){
  UINTN I;
  for(I=0;Name[I]!=0;I++)if(Entry->PartitionName[I]!=Name[I])return FALSE;
  return Entry->PartitionName[I]==0;
}
STATIC UINTN UfsFindPartitionEntry(EFI_PARTITION_ENTRY *Entries,BOOLEAN *Seen,UINTN EntryCount,
  const EFI_PARTITION_ENTRY *Partition){
 UINTN J;
 for(J=0;J<EntryCount;J++)if(!Seen[J] && !IsZeroGuid(&Entries[J].PartitionTypeGUID) &&
   !CompareMem(&Entries[J],Partition,sizeof(EFI_PARTITION_ENTRY)))return J;
 return EntryCount;
}
STATIC EFI_STATUS EFIAPI UfsBioReset(EFI_BLOCK_IO_PROTOCOL *This,BOOLEAN Extended){
 if(This!=&mUfsBio)return EFI_INVALID_PARAMETER;
 // Reset is deliberately unsupported: it must not silently reset active DMA.
 return EFI_UNSUPPORTED;
}
STATIC EFI_STATUS EFIAPI UfsBioWrite(EFI_BLOCK_IO_PROTOCOL *This,UINT32 Id,EFI_LBA Lba,UINTN Bytes,VOID *Buffer){
 mUfsWriteAttempts++;
 return EFI_WRITE_PROTECTED;
}
STATIC EFI_STATUS EFIAPI UfsBioFlush(EFI_BLOCK_IO_PROTOCOL *This){
 return This==&mUfsBio?EFI_SUCCESS:EFI_INVALID_PARAMETER;
}
STATIC EFI_STATUS EFIAPI UfsBioRead(EFI_BLOCK_IO_PROTOCOL *This,UINT32 Id,EFI_LBA Lba,UINTN Bytes,VOID *Buffer){
 UINTN Count,I,Chunk;EFI_TPL Old;EFI_STATUS Status=EFI_SUCCESS;UINT8 Q[32]={0};
 STATIC UINT64 TotalBytes,NextReport;UINT64 Start;
 volatile UINT8 *R=(volatile UINT8 *)(UINTN)0x44471080,*D=(volatile UINT8 *)(UINTN)0x44472000;
 if(This!=&mUfsBio)return EFI_INVALID_PARAMETER;
 if(Id!=mUfsMedia.MediaId)return EFI_MEDIA_CHANGED;
 if(!Bytes)return EFI_SUCCESS;
 if(!Buffer)return EFI_INVALID_PARAMETER;
 if(Bytes%4096)return EFI_BAD_BUFFER_SIZE;
 Count=Bytes/4096;
 if(Lba>mUfsMedia.LastBlock || Count-1>mUfsMedia.LastBlock-Lba)return EFI_INVALID_PARAMETER;
 Old=gBS->RaiseTPL(TPL_NOTIFY);
 if(!mUfsActive){Status=EFI_DEVICE_ERROR;goto Done;}
 Start=GetPerformanceCounter();
 for(I=0;I<Count;I+=Chunk,Lba+=Chunk){
  Chunk=MIN(Count-I,DEGAS_UFS_MAX_BLOCKS);
  DegasUfsReadCommand(Q,(UINT32)Lba,(UINT32)Chunk,(UINT8)(++mUfsReads));
  if(!UfsProbePacket(Q,(UINT32)(Chunk*4096)) || R[0]!=0x21 || R[2]!=2 || R[3]!=Q[3] ||
     R[6] || R[7] || R[8] || R[10] || R[11] || (R[1]&0x60) ||
     R[12] || R[13] || R[14] || R[15]){
   DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO read failed lba=%Lx\n",Lba));
   mUfsActive=FALSE;Status=EFI_DEVICE_ERROR;break;
  }
  UfsCopyRead((UINT8 *)Buffer+I*4096,D,Chunk*4096);
  TotalBytes+=Chunk*4096;
  if(TotalBytes>=NextReport){
   DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO progress bytes=%Lu lba=%Lx request_remaining=%Lu us=%Lu\n",TotalBytes,Lba,(UINT64)(Count-I-Chunk)*4096,GetTimeInNanoSecond(GetPerformanceCounter()-Start)/1000));
   NextReport=TotalBytes+0x1000000;
  }
  BootWatchdogFeed(); // Disk reads must respect the overall Windows test budget.
 }
 // Each progress line advances NextReport; it cannot also gate completion.
 if(EFI_ERROR(Status) || Bytes>=0x100000){
  DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO total_bytes=%Lu request_bytes=%Lu completed_blocks=%Lu end_lba=%Lx us=%Lu status=%r\n",
   TotalBytes,(UINT64)Bytes,(UINT64)I,Lba,GetTimeInNanoSecond(GetPerformanceCounter()-Start)/1000,Status));
  NextReport=TotalBytes+0x1000000;
 }
Done:
 gBS->RestoreTPL(Old);return Status;
}

#if !defined(DEGAS_UFS_HOST_TEST) || defined(DEGAS_UFS_SLOT_TEST)
/*
 * A/B slot bookkeeping. The first-stage bootloader only reads slot_suffix and
 * does not decrement tries_remaining, so a kernel that never reaches userspace
 * would stay on the same slot forever. UEFI runs on every attempt and can
 * update the 4 KiB block that contains bootloader_control. Only this one block
 * is writable; the BlockIo protocol stays read-only for the OS.
 */
#define OPD_BCB_OFFSET       2048u
#define OPD_BCB_CRC_BYTES    28u
#define OPD_BCB_MAGIC        0x42414342u
#define OPD_SLOT_TRIES       7u
#define OPD_PRIO_ACTIVE      15u
#define OPD_PRIO_OTHER       14u

#ifndef DEGAS_UFS_SLOT_TEST
STATIC BOOLEAN UfsProbeWrite(CONST UINT8 *Packet,UINT32 Bytes,CONST VOID *Data){
 volatile UINT32 *T=(volatile UINT32 *)(UINTN)0x44470000;
 volatile UINT8 *C=(volatile UINT8 *)(UINTN)0x44471000;
 volatile UINT8 *R=(volatile UINT8 *)(UINTN)0x44471080;
 volatile UINT32 *P=(volatile UINT32 *)(UINTN)0x44471100;
 UINTN I;UINT32 Door=1,Is=0;BOOLEAN Good;
 if(Data==NULL || Bytes==0 || (Bytes&4095) || Bytes>DEGAS_UFS_MAX_BLOCKS*4096 ||
    Packet[0]!=1 || Packet[1]!=0x20 || Packet[2]!=2 || Packet[16]!=0x2a || Packet[17]!=0)
  return FALSE;
 if((MmioRead32(0x112b0030)&15)!=15 || MmioRead32(0x112b0024)!=0 ||
    MmioRead32(0x112b0050)!=0x44470000 || MmioRead32(0x112b0054)!=0 ||
    MmioRead32(0x112b0058)!=0 || MmioRead32(0x112b0060)!=0)return FALSE;
 for(I=0;I<8;I++)T[I]=0;
 for(I=0;I<0x120;I++)C[I]=0;
 for(I=0;I<32;I++)C[I]=Packet[I];
 UfsCopyWrite((volatile UINT8 *)(UINTN)0x44472000,Data,Bytes);
 T[0]=0x13000000;T[2]=15;T[4]=0x44471000;T[6]=0x00200010;
 T[7]=0x00400001;P[0]=0x44472000;P[1]=0;P[2]=0;P[3]=Bytes-1;
 MemoryFence();MmioWrite32(0x112b0020,1);MmioWrite32(0x112b0060,1);
 if(!(MmioRead32(0x112b0060)&1))return FALSE;
 MemoryFence();MmioWrite32(0x112b0058,1);
 for(I=0;I<10000;I++){
  if((I&63)==0)MmioWrite32(0x1c00a008,0x1971);
  Door=MmioRead32(0x112b0058);Is=MmioRead32(0x112b0020);
  if(!(Door&1)||(Is&0x70880))break;MicroSecondDelay(100);
 }
 MemoryFence();
 Good=!(Door&1) && !(Is&0x70880) && (T[2]&255)==0 &&
  R[0]==0x21 && R[2]==2 && R[3]==Packet[3] && R[6]==0 && R[7]==0 && R[8]==0 &&
  R[10]==0 && R[11]==0 && R[12]==0 && R[13]==0 && R[14]==0 && R[15]==0;
 if(!Good)DEBUG((DEBUG_ERROR,"DEGAS UFS WRITE failed tag=%02x bytes=%u ocs=%08x door=%08x is=%08x result=%02x scsi=%02x sense=%02x%02x\n",
  Packet[3],Bytes,T[2],Door,Is,R[0],R[7],R[10],R[11]));
 MmioWrite32(0x112b0060,0);
 for(I=0;I<1000;I++){
  if(!(MmioRead32(0x112b0060)&1))return Good;MicroSecondDelay(100);
 }
 return FALSE;
}
STATIC BOOLEAN UfsWriteFlush(VOID){
 UINT8 Q[32]={0};
 Q[0]=1;Q[1]=0;Q[2]=2;Q[3]=0x7f;Q[16]=0x35;Q[17]=0;
 return UfsProbePacket(Q,0);
}
#else
STATIC BOOLEAN UfsWriteMisc(CONST UINT8 *Block);
#endif
#ifndef DEGAS_UFS_SLOT_TEST
STATIC BOOLEAN UfsWriteMisc(CONST UINT8 *Block){
 UINT8 Q[32]={0};UINTN I;
 if(!mUfsActive || mMiscLba==0 || mMiscBlocks==0)return FALSE;
 for(I=0;I<32;I++)Q[I]=0;
 Q[0]=1;Q[1]=0x20;Q[2]=2;Q[3]=0x7e;
 Q[14]=0x10; // 4096-byte WRITE(10): q[12..15] is the big-endian transfer length
 Q[16]=0x2a;Q[17]=0;
 Q[18]=(UINT8)(mMiscLba>>24);Q[19]=(UINT8)(mMiscLba>>16);
 Q[20]=(UINT8)(mMiscLba>>8);Q[21]=(UINT8)mMiscLba;
 Q[24]=1;
 if(!UfsProbeWrite(Q,4096,Block))return FALSE;
 return UfsWriteFlush();
}
#endif
STATIC VOID UfsSlotTick(UINT8 *Bcb){
 UINT8 *C=Bcb+OPD_BCB_OFFSET;
 UINT8 Attempts;UINTN Current,Other;CHAR16 Letter;UINT64 Lba,Blocks;UINT8 Verify[4096];
 /* UfsBlockIoTest() runs before UfsBootStart() installs the boot protocol,
    so mUfsBootStarted is still FALSE here; the BCB read and slot choice are
    already valid at this point and the tick must not wait for boot start. */
 if(!mBcbValid || !mUfsActive)return;
 if(ReadUnaligned32((UINT32 *)(C+4))!=OPD_BCB_MAGIC ||
    ReadUnaligned32((UINT32 *)(C+OPD_BCB_CRC_BYTES))!=UfsCrc32((volatile UINT8 *)C,OPD_BCB_CRC_BYTES) ||
    C[0]!='_' || C[2]!=0 || (C[1]!='a' && C[1]!='b'))return;
 Current=(C[1]=='b');Other=1-Current;
 /* Only a pending slot with a known-good peer is a rollback candidate. */
 if(C[18+3*Current]==1 || C[18+3*Other]!=1)return;
 Attempts=C[17+3*Current];
 if(Attempts>0){
  C[17+3*Current]=(UINT8)(Attempts-1);
  WriteUnaligned32((UINT32 *)(C+OPD_BCB_CRC_BYTES),UfsCrc32((volatile UINT8 *)C,OPD_BCB_CRC_BYTES));
  if(!UfsWriteMisc(Bcb)){DEBUG((DEBUG_ERROR,"DEGAS SLOT decrement write failed slot=%c tries=%u\n",C[1],Attempts));return;}
  if(EFI_ERROR(UfsBioRead(&mUfsBio,mUfsMedia.MediaId,mMiscLba,4096,Verify)) ||
     CompareMem(Verify+OPD_BCB_OFFSET,C,32)!=0){
   DEBUG((DEBUG_ERROR,"DEGAS SLOT decrement readback failed slot=%c tries=%u\n",C[1],Attempts-1));
   return;
  }
  DEBUG((DEBUG_ERROR,"DEGAS SLOT pending slot=%c tries %u -> %u\n",C[1],Attempts,Attempts-1));
  return;
 }
 Letter=(Other==0)?'a':'b';
 C[0]='_';C[1]=(UINT8)Letter;C[2]=0;C[3]=0;
 C[16+3*Other]=OPD_PRIO_ACTIVE;C[17+3*Other]=OPD_SLOT_TRIES;C[18+3*Other]=1;
 C[16+3*Current]=OPD_PRIO_OTHER;C[17+3*Current]=0;
 WriteUnaligned32((UINT32 *)(C+OPD_BCB_CRC_BYTES),UfsCrc32((volatile UINT8 *)C,OPD_BCB_CRC_BYTES));
 if(!UfsWriteMisc(Bcb)){DEBUG((DEBUG_ERROR,"DEGAS SLOT rollback write failed slot=%c\n",C[1]));return;}
 if(EFI_ERROR(UfsBioRead(&mUfsBio,mUfsMedia.MediaId,mMiscLba,4096,Verify)) ||
    CompareMem(Verify+OPD_BCB_OFFSET,C,32)!=0){
  DEBUG((DEBUG_ERROR,"DEGAS SLOT rollback readback failed slot=%c\n",Letter));
  return;
 }
 Lba=(Other==0)?mBootALba:mBootBLba;
 Blocks=(Other==0)?mBootABlocks:mBootBBlocks;
 if(Lba==0 || Blocks==0)return;
 mBootLba=Lba;mBootBlocks=Blocks;mBootSlot=Letter;
 DEBUG((DEBUG_ERROR,"DEGAS SLOT rolled back slot=%c lba=%Lx blocks=%Lu\n",Letter,Lba,Blocks));
}
#endif

STATIC BOOLEAN UfsBlockIoTest(BOOLEAN KeepAttached){
   EFI_STATUS S,Disconnect,Uninstall;EFI_HANDLE *Handles=NULL;UINTN Count=0,I,J,Found=0,Expected=0,EntryBytes,ReadBytes,ActiveEntries=0;
  EFI_PARTITION_ENTRY Entries[128];BOOLEAN Seen[128]={0},Good=FALSE;
   EFI_DEVICE_PATH_PROTOCOL *Path;EFI_PARTITION_INFO_PROTOCOL *Pi;EFI_BLOCK_IO_PROTOCOL *Child;
   UINT64 BootALba=0,BootABlocks=0,BootBLba=0,BootBBlocks=0,MiscLba=0,MiscBlocks=0;
   STATIC UINT8 Bcb[4096];CHAR16 SlotSuffix[4]=L"_a";
  mUfsBlockStage=1;mUfsBlockDeclared=mUfsGptHeader.NumberOfPartitionEntries;
  mUfsBlockExpected=MAX_UINT32;mUfsBlockFound=mUfsBlockHandles=0;mUfsBlockIndex=MAX_UINT32;
  mUfsBlockStatus=EFI_SUCCESS;mUfsBlockDisconnectStatus=EFI_UNSUPPORTED;
  mUfsBlockUninstallStatus=EFI_UNSUPPORTED;mUfsBlockCleanupDone=FALSE;
  mBootLba=0;mBootBlocks=0;
  mBootALba=0;mBootABlocks=0;mBootBLba=0;mBootBBlocks=0;
  mMiscLba=0;mMiscBlocks=0;mBootSlot=0;mBootSlotSuccessful=FALSE;mBcbValid=FALSE;
  ZeroMem(&mUfsMedia,sizeof(mUfsMedia));
 mUfsMedia.MediaId=2;mUfsMedia.MediaPresent=TRUE;mUfsMedia.ReadOnly=TRUE;
  mUfsMedia.BlockSize=4096;mUfsMedia.IoAlign=1;mUfsMedia.LastBlock=(UINT32)mUfsLastLba;
 mUfsBio.Revision=EFI_BLOCK_IO_PROTOCOL_REVISION;mUfsBio.Media=&mUfsMedia;
 mUfsBio.Reset=UfsBioReset;mUfsBio.ReadBlocks=UfsBioRead;mUfsBio.WriteBlocks=UfsBioWrite;mUfsBio.FlushBlocks=UfsBioFlush;
 mUfsActive=TRUE;mUfsReads=0;mUfsWriteAttempts=0;
  // Use the validated on-disk GPT geometry, read the padded entry array, then
  // verify its exact byte-length CRC before exposing the parent BlockIo.
   if(mUfsGptHeader.NumberOfPartitionEntries==0 ||
      mUfsGptHeader.NumberOfPartitionEntries>ARRAY_SIZE(Entries) ||
      mUfsGptHeader.SizeOfPartitionEntry!=sizeof(Entries[0])){
    mUfsBlockStatus=EFI_COMPROMISED_DATA;goto Done;
   }
   Expected=mUfsGptHeader.NumberOfPartitionEntries;
   mUfsBlockStage=2;
   EntryBytes=Expected*mUfsGptHeader.SizeOfPartitionEntry;
   ReadBytes=(EntryBytes+4095)&~(UINTN)4095;
   S=UfsBioRead(&mUfsBio,2,mUfsGptHeader.PartitionEntryLBA,ReadBytes,Entries);
   if(EFI_ERROR(S)){mUfsBlockStatus=S;goto Done;}
   mUfsBlockStage=3;
   if(UfsCrc32((volatile UINT8 *)Entries,EntryBytes)!=mUfsGptHeader.PartitionEntryArrayCRC32){
    mUfsBlockStatus=EFI_CRC_ERROR;
    DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO GPT entry CRC changed after probe\n"));goto Done;
   }
   for(I=0;I<Expected;I++)if(!IsZeroGuid(&Entries[I].PartitionTypeGUID))ActiveEntries++;
   Expected=ActiveEntries;
   for(I=0;I<mUfsGptHeader.NumberOfPartitionEntries;I++){
    if(IsZeroGuid(&Entries[I].PartitionTypeGUID))continue;
    if(UfsPartitionNameIs(&Entries[I],L"boot_a")){
     BootALba=Entries[I].StartingLBA;
     BootABlocks=Entries[I].EndingLBA-Entries[I].StartingLBA+1;
    }
    if(UfsPartitionNameIs(&Entries[I],L"boot_b")){
     BootBLba=Entries[I].StartingLBA;
     BootBBlocks=Entries[I].EndingLBA-Entries[I].StartingLBA+1;
    }
    if(UfsPartitionNameIs(&Entries[I],L"misc")){
     MiscLba=Entries[I].StartingLBA;
     MiscBlocks=Entries[I].EndingLBA-Entries[I].StartingLBA+1;
    }
   }
   // Android A/B: read the boot slot suffix from the misc bootloader_control
   // block, the same source the bootloader uses. Invalid metadata falls back to
   // _a, matching the bootloader's own fallback; a missing partition falls back
   // to whichever slot exists.
   if(MiscLba!=0 && MiscBlocks!=0 &&
      !EFI_ERROR(UfsBioRead(&mUfsBio,mUfsMedia.MediaId,MiscLba,4096,Bcb))){
    UINT8 *C=Bcb+2048;
    UINT32 Magic=ReadUnaligned32((UINT32 *)(C+4));
    UINT32 StoredCrc=ReadUnaligned32((UINT32 *)(C+28));
    UINT32 CalcCrc=UfsCrc32((volatile UINT8 *)C,28);
    if(Magic==0x42414342U && C[8]<=2 && C[9]<=3 &&
       StoredCrc==CalcCrc &&
       C[0]=='_' && C[2]==0 && (C[1]=='a' || C[1]=='b')){
     SlotSuffix[1]=(CHAR16)C[1];
     mBcbValid=TRUE;
    }else{
     // The bootloader silently falls back to _a as well; report which field
     // rejected the block so a slot mismatch is diagnosable from the log.
     DEBUG((DEBUG_ERROR,"DEGAS BCB invalid magic=%08x version=%u%u crc=%08x/%08x suffix=%02x%02x%02x fallback slot=%c\n",
       Magic,C[8],C[9],StoredCrc,CalcCrc,C[0],C[1],C[2],SlotSuffix[1]));
    }
   }else{
    DEBUG((DEBUG_ERROR,"DEGAS BCB unavailable misc_lba=%Lx blocks=%Lu read=%r fallback slot=%c\n",
      MiscLba,MiscBlocks,
      (MiscLba==0 || MiscBlocks==0)?EFI_NOT_FOUND:EFI_DEVICE_ERROR,SlotSuffix[1]));
   }
   mBootALba=BootALba;mBootABlocks=BootABlocks;mBootBLba=BootBLba;mBootBBlocks=BootBBlocks;
   mMiscLba=MiscLba;mMiscBlocks=MiscBlocks;
   if(SlotSuffix[1]=='b' && BootBLba!=0){mBootLba=BootBLba;mBootBlocks=BootBBlocks;}
   else if(BootALba!=0){mBootLba=BootALba;mBootBlocks=BootABlocks;}
   else if(BootBLba!=0){mBootLba=BootBLba;mBootBlocks=BootBBlocks;}
   mBootSlot=SlotSuffix[1];
   if(mBcbValid){
    UINT8 *C=Bcb+2048;
    UINTN Idx=(mBootSlot=='b')?1:0;
    mBootSlotSuccessful=(C[18+3*Idx]==1);
   }
#if !defined(DEGAS_UFS_HOST_TEST) || defined(DEGAS_UFS_SLOT_TEST)
   UfsSlotTick(Bcb);
#endif
   DEBUG((DEBUG_ERROR,"DEGAS LINUX boot%c lba=%Lx blocks=%Lu bytes=%Lu\n",
     mBootSlot,mBootLba,mBootBlocks,mBootBlocks*4096));
   mUfsBlockExpected=(UINT32)Expected;
   DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO GPT declared=%u active=%u entry_bytes=%u read_bytes=%u\n",
     mUfsGptHeader.NumberOfPartitionEntries,(UINT32)Expected,(UINT32)EntryBytes,(UINT32)ReadBytes));
  mUfsBlockStage=4;
  S=gBS->InstallMultipleProtocolInterfaces(&mUfsHandle,&gEfiBlockIoProtocolGuid,&mUfsBio,
    &gEfiDevicePathProtocolGuid,&mUfsPath,NULL);
  mUfsBlockStatus=S;
  DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO install=%r\n",S));if(EFI_ERROR(S))goto Done;
  mUfsBlockStage=5;
  S=gBS->ConnectController(mUfsHandle,NULL,NULL,FALSE);
  mUfsBlockStatus=S;
  DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO connect=%r\n",S));if(EFI_ERROR(S))goto Detach;
  mUfsBlockStage=6;
  S=gBS->LocateHandleBuffer(ByProtocol,&gEfiPartitionInfoProtocolGuid,NULL,&Count,&Handles);
  mUfsBlockHandles=(UINT32)Count;mUfsBlockStatus=S;
  if(EFI_ERROR(S))goto Detach;
  Good=TRUE;
  for(I=0;I<Count;I++){
   mUfsBlockIndex=(UINT32)I;
   S=gBS->HandleProtocol(Handles[I],&gEfiDevicePathProtocolGuid,(VOID **)&Path);
   if(EFI_ERROR(S))continue;
   if(Path->Type!=HARDWARE_DEVICE_PATH || Path->SubType!=HW_VENDOR_DP ||
      Path->Length[0]!=sizeof(VENDOR_DEVICE_PATH) || Path->Length[1] ||
      CompareMem(Path,&mUfsPath.Vendor,sizeof(VENDOR_DEVICE_PATH)))continue;
   mUfsBlockStage=7;
   S=gBS->HandleProtocol(Handles[I],&gEfiPartitionInfoProtocolGuid,(VOID **)&Pi);
   if(EFI_ERROR(S) || Pi->Type!=PARTITION_TYPE_GPT){
    mUfsBlockStatus=EFI_ERROR(S)?S:EFI_UNSUPPORTED;Good=FALSE;break;
   }
   mUfsBlockStage=8;
   J=UfsFindPartitionEntry(Entries,Seen,mUfsGptHeader.NumberOfPartitionEntries,&Pi->Info.Gpt);
   if(J==mUfsGptHeader.NumberOfPartitionEntries){mUfsBlockStatus=EFI_NOT_FOUND;Good=FALSE;break;}
   Seen[J]=TRUE;mUfsBlockIndex=(UINT32)J;mUfsBlockStage=9;
   S=gBS->HandleProtocol(Handles[I],&gEfiBlockIoProtocolGuid,(VOID **)&Child);
   if(EFI_ERROR(S)){mUfsBlockStatus=S;Good=FALSE;break;}
   mUfsBlockStage=10;
    if(Child->Media==NULL || !Child->Media->ReadOnly || !Child->Media->LogicalPartition || Child->Media->BlockSize!=4096 ||
      Child->Media->LastBlock!=Entries[J].EndingLBA-Entries[J].StartingLBA){
    mUfsBlockStatus=EFI_COMPROMISED_DATA;Good=FALSE;break;
   }
   Found++;
   mUfsBlockFound=(UINT32)Found;
   DEBUG((DEBUG_ERROR,"DEGAS GPT child index=%u start=%Lx end=%Lx readonly=1\n",(UINT32)J,Entries[J].StartingLBA,Entries[J].EndingLBA));
  }
  if(Good && Found!=Expected){mUfsBlockStage=11;mUfsBlockStatus=EFI_NOT_FOUND;Good=FALSE;}
  if(Good && (!mUfsActive || mUfsWriteAttempts!=0)){
   mUfsBlockStage=12;mUfsBlockStatus=mUfsWriteAttempts?EFI_WRITE_PROTECTED:EFI_DEVICE_ERROR;Good=FALSE;
  }
  mUfsBlockFound=(UINT32)Found;
  if(Good && KeepAttached){
   if(Handles)FreePool(Handles);
   mUfsBlockStage=0;mUfsBlockStatus=EFI_SUCCESS;
   DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO retained partitions=%u for Windows\n",(UINT32)Found));
   return TRUE;
  }
 Detach:
  if(Handles)FreePool(Handles);
  Disconnect=gBS->DisconnectController(mUfsHandle,NULL,NULL);
  Uninstall=gBS->UninstallMultipleProtocolInterfaces(mUfsHandle,&gEfiBlockIoProtocolGuid,&mUfsBio,
    &gEfiDevicePathProtocolGuid,&mUfsPath,NULL);
  mUfsBlockCleanupDone=TRUE;mUfsBlockDisconnectStatus=Disconnect;mUfsBlockUninstallStatus=Uninstall;
  DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO detach=%r uninstall=%r\n",Disconnect,Uninstall));
  if(EFI_ERROR(Disconnect) || EFI_ERROR(Uninstall))Good=FALSE;
  Done:
   mUfsBlockFound=(UINT32)Found;
  if(!Good && !EFI_ERROR(mUfsBlockStatus))mUfsBlockStatus=EFI_DEVICE_ERROR;
  mUfsActive=FALSE; // All future callbacks fail before touching the stopped HCI.
  DEBUG((DEBUG_ERROR,"DEGAS BLOCKIO result=%u stage=%u status=%r handles=%u found=%u expected=%u declared=%u index=%u disconnect=%r uninstall=%r reads=%u blocked_writes=%u\n",
   Good,mUfsBlockStage,mUfsBlockStatus,mUfsBlockHandles,mUfsBlockFound,mUfsBlockExpected,mUfsBlockDeclared,mUfsBlockIndex,
   mUfsBlockDisconnectStatus,mUfsBlockUninstallStatus,mUfsReads,mUfsWriteAttempts));
  return Good;
 }
STATIC VOID UfsBlockIoReport(EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop){
 CHAR8 Text[64];UINTN Y=1350;
 AsciiSPrint(Text,sizeof(Text),"UFS BLOCK STAGE %02u",mUfsBlockStage);Label(Gop,Y,Text);Y+=75;
 AsciiSPrint(Text,sizeof(Text),"EFI %016lx",(UINT64)mUfsBlockStatus);Label(Gop,Y,Text);Y+=75;
  if(mUfsBlockExpected==MAX_UINT32)
   AsciiSPrint(Text,sizeof(Text),"CHILD %03u EXPECT UNKNOWN",mUfsBlockFound);
  else
   AsciiSPrint(Text,sizeof(Text),"CHILD %03u EXPECT %03u",mUfsBlockFound,mUfsBlockExpected);
  Label(Gop,Y,Text);Y+=75;
 if(mUfsBlockExpected==MAX_UINT32)
  AsciiSPrint(Text,sizeof(Text),"GPT %03u ACTIVE UNKNOWN",mUfsBlockDeclared);
 else
  AsciiSPrint(Text,sizeof(Text),"GPT %03u ACTIVE %03u",mUfsBlockDeclared,mUfsBlockExpected);
 Label(Gop,Y,Text);Y+=75;
  if(mUfsBlockIndex==MAX_UINT32)
   AsciiSPrint(Text,sizeof(Text),"HANDLES %03u INDEX UNKNOWN",mUfsBlockHandles);
  else
   AsciiSPrint(Text,sizeof(Text),"HANDLES %03u INDEX %03u",mUfsBlockHandles,mUfsBlockIndex);
  Label(Gop,Y,Text);Y+=75;
 AsciiSPrint(Text,sizeof(Text),"CLEANUP %u",mUfsBlockCleanupDone);Label(Gop,Y,Text);Y+=75;
 AsciiSPrint(Text,sizeof(Text),"DISCONNECT %016lx",(UINT64)mUfsBlockDisconnectStatus);Label(Gop,Y,Text);Y+=75;
 AsciiSPrint(Text,sizeof(Text),"UNINSTALL %016lx",(UINT64)mUfsBlockUninstallStatus);Label(Gop,Y,Text);
}
