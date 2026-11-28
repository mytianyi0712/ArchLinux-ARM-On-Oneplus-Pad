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
  ZeroMem(&mUfsMedia,sizeof(mUfsMedia));
 mUfsMedia.MediaId=2;mUfsMedia.MediaPresent=TRUE;mUfsMedia.ReadOnly=TRUE;
  mUfsMedia.BlockSize=4096;mUfsMedia.IoAlign=1;mUfsMedia.LastBlock=DEGAS_UFS_LAST_LBA;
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
    if(ReadUnaligned32((UINT32 *)(C+4))==0x42414342U && C[8]<=2 && C[9]<=3 &&
       ReadUnaligned32((UINT32 *)(C+28))==UfsCrc32((volatile UINT8 *)C,28) &&
       C[0]=='_' && C[2]==0 && (C[1]=='a' || C[1]=='b')){
     SlotSuffix[1]=(CHAR16)C[1];
    }
   }
   if(SlotSuffix[1]=='b' && BootBLba!=0){mBootLba=BootBLba;mBootBlocks=BootBBlocks;}
   else if(BootALba!=0){mBootLba=BootALba;mBootBlocks=BootABlocks;}
   else if(BootBLba!=0){mBootLba=BootBLba;mBootBlocks=BootBBlocks;}
   DEBUG((DEBUG_ERROR,"DEGAS LINUX boot%c lba=%Lx blocks=%Lu bytes=%Lu\n",
     SlotSuffix[1],mBootLba,mBootBlocks,mBootBlocks*4096));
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
