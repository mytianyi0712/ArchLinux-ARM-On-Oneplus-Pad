// DMA source is uncached and must be read only after completion/fence.
// Use aligned scalar 64-bit loads, never SIMD or unaligned device accesses.
STATIC VOID UfsCopyRead(VOID *Buffer,volatile UINT8 *Source,UINTN Bytes){
 UINT8 *Out=(UINT8 *)Buffer;UINT64 Word;
 if(((UINTN)Source&7)==0){
  while(Bytes>=8){
   Word=*(volatile UINT64 *)(UINTN)Source;
   if(((UINTN)Out&7)==0)*(UINT64 *)(UINTN)Out=Word;
   else CopyMem(Out,&Word,8);
   Source+=8;Out+=8;Bytes-=8;
  }
 }
 while(Bytes--)*Out++=*Source++;
}
// DMA destination is uncached. Write whole aligned words so the device never
// observes a partially updated sector.
STATIC VOID UfsCopyWrite(volatile UINT8 *Destination,CONST VOID *Buffer,UINTN Bytes){
 CONST UINT8 *In=(CONST UINT8 *)Buffer;UINT64 Word;
 if(((UINTN)Destination&7)==0){
  while(Bytes>=8){
   if(((UINTN)In&7)==0)Word=*(CONST UINT64 *)(UINTN)In;
   else CopyMem(&Word,In,8);
   *(volatile UINT64 *)(UINTN)Destination=Word;
   Destination+=8;In+=8;Bytes-=8;
  }
 }
 while(Bytes--)*Destination++=*In++;
 MemoryFence();
}
