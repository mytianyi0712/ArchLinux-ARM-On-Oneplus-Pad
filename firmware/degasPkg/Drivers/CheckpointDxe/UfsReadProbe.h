#include "UfsReadExpected.h"
STATIC UINT32 UfsCrc32(volatile UINT8 *P,UINTN Bytes){
 UINT32 C=0xffffffff;UINTN I,J;
 for(I=0;I<Bytes;I++){C^=P[I];for(J=0;J<8;J++)C=(C>>1)^((0u-(C&1))&0xedb88320);}
 return ~C;
}
STATIC UINT32 UfsLe32(volatile UINT8 *P){return P[0]|((UINT32)P[1]<<8)|((UINT32)P[2]<<16)|((UINT32)P[3]<<24);}
STATIC EFI_PARTITION_TABLE_HEADER mUfsGptHeader;
STATIC BOOLEAN UfsReadProbe(VOID){
 UINT8 Q[32]={0};UINTN L,I,EntryBytes;UINT32 C,HSize,Stored,Calc;UINT64 EntryBlocks;
 UINT32 Crc[16];UINT8 *Probe;EFI_PARTITION_TABLE_HEADER *Header;
 volatile UINT8 *R=(volatile UINT8 *)(UINTN)0x44471080,*D=(volatile UINT8 *)(UINTN)0x44472000;
 ZeroMem(&mUfsGptHeader,sizeof(mUfsGptHeader));ZeroMem(UfsReadExpected,sizeof(UfsReadExpected));
 Probe=AllocatePool(16*4096);if(!Probe)return FALSE;ZeroMem(Probe,16*4096);
 Q[0]=1;Q[1]=0x40;Q[2]=2;Q[14]=0x10;Q[16]=0x28;Q[24]=1;
 MmioWrite32(0x112b0050,0x44470000);MmioWrite32(0x112b0054,0);
 MmioWrite32(0x112b0058,0);MmioWrite32(0x112b0060,0);
 MmioWrite32(0x112b0020,1);
 for(L=0;L<16;L++){
  Q[3]=(UINT8)(0xa0+L);Q[21]=(UINT8)L;
  if(!UfsProbePacket(Q,4096))goto Done;
  if(R[0]!=0x21 || R[2]!=2 || R[3]!=Q[3] || R[6] || R[7] || R[8] ||
       R[10] || R[11] || (R[1]&0x60) || R[12] || R[13] || R[14] || R[15]){
   DEBUG((DEBUG_ERROR,"DEGAS UFS READ rejected lba=%u type=%02x resp=%02x scsi=%02x flags=%02x\n",(UINT32)L,R[0],R[6],R[7],R[1]));goto Done;
  }
  Crc[L]=UfsCrc32(D,4096);
  for(I=0;I<4096;I++)Probe[L*4096+I]=D[I];
  DEBUG((DEBUG_ERROR,"DEGAS UFS READ lba=%u crc=%08x\n",(UINT32)L,Crc[L]));
 }
 Header=(EFI_PARTITION_TABLE_HEADER *)(Probe+4096);
 HSize=Header->Header.HeaderSize;Stored=Header->Header.CRC32;
 if(Header->Header.Signature!=EFI_PTAB_HEADER_ID || HSize<sizeof(EFI_PARTITION_TABLE_HEADER) || HSize>4096 ||
    Header->MyLBA!=1 || Header->AlternateLBA!=mUfsLastLba ||
    Header->FirstUsableLBA>Header->LastUsableLBA || Header->LastUsableLBA>=Header->AlternateLBA ||
    Header->PartitionEntryLBA<2 || Header->NumberOfPartitionEntries==0 ||
    Header->NumberOfPartitionEntries>128 || Header->SizeOfPartitionEntry!=sizeof(EFI_PARTITION_ENTRY)){
  DEBUG((DEBUG_ERROR,"DEGAS UFS GPT header fields invalid my=%Lx alt=%Lx capacity=%Lx first=%Lx last=%Lx entries=%Lx count=%u size=%u\n",
    Header->MyLBA,Header->AlternateLBA,mUfsLastLba,Header->FirstUsableLBA,Header->LastUsableLBA,
    Header->PartitionEntryLBA,Header->NumberOfPartitionEntries,Header->SizeOfPartitionEntry));goto Done;
 }
 for(I=16;I<20;I++)((UINT8 *)Header)[I]=0;
 Calc=UfsCrc32((volatile UINT8 *)Header,HSize);
 for(I=0;I<4;I++)((UINT8 *)Header)[16+I]=(UINT8)(Stored>>(8*I));
 DEBUG((DEBUG_ERROR,"DEGAS UFS GPT primary_header bytes=%u stored=%08x calculated=%08x\n",HSize,Stored,Calc));
 if(Calc!=Stored)goto Done;
 EntryBytes=(UINTN)Header->NumberOfPartitionEntries*Header->SizeOfPartitionEntry;
 EntryBlocks=(EntryBytes+4095)/4096;
 if(Header->PartitionEntryLBA>=16 || EntryBlocks>16-Header->PartitionEntryLBA)goto Done;
 C=UfsCrc32(Probe+Header->PartitionEntryLBA*4096,EntryBytes);
 DEBUG((DEBUG_ERROR,"DEGAS UFS GPT entries lba=%Lx count=%u size=%u bytes=%u stored=%08x calculated=%08x\n",
   Header->PartitionEntryLBA,Header->NumberOfPartitionEntries,Header->SizeOfPartitionEntry,(UINT32)EntryBytes,
   Header->PartitionEntryArrayCRC32,C));
 if(C!=Header->PartitionEntryArrayCRC32)goto Done;
 CopyMem(&mUfsGptHeader,Header,sizeof(mUfsGptHeader));
 CopyMem(UfsReadExpected,Crc,sizeof(Crc));
 DEBUG((DEBUG_ERROR,"DEGAS UFS READ PASS blocks=16 bytes=65536 LUN=2 GPT_CRC_VALID NO WRITES\n"));
 FreePool(Probe);return TRUE;
Done:
 FreePool(Probe);return FALSE;
}
