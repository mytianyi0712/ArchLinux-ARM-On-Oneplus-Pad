// Host regression: actual UEFI types and actual read-only Block I/O callbacks.
#define DEGAS_UFS_HOST_TEST 1
#define DEGAS_UFS_SLOT_TEST 1
#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/GraphicsOutput.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <inttypes.h>
#include <sys/mman.h>
#define DEBUG(x) ((void)0)
#define ZeroMem(p,n) memset(p,0,n)
#define CompareMem(a,b,n) memcmp(a,b,n)
#define AllocatePool(n) malloc(n)
#define FreePool(p) free(p)
#define CopyMem(p,q,n) memcpy(p,q,n)
static BOOLEAN IsZeroGuid(const EFI_GUID *g){EFI_GUID z={0};return !memcmp(g,&z,sizeof z);}
EFI_GUID gEfiBlockIoProtocolGuid,gEfiDevicePathProtocolGuid,gEfiPartitionInfoProtocolGuid;
EFI_GUID gEfiSimpleFileSystemProtocolGuid,gEfiLoadedImageProtocolGuid;
static EFI_HANDLE mCheckpointImage;
static EFI_PARTITION_TABLE_HEADER mUfsGptHeader;
static UINT32 UfsCrc32(volatile UINT8 *p,UINTN n){UINT32 c=0xffffffff;for(UINTN i=0;i<n;i++){c^=p[i];for(UINTN j=0;j<8;j++)c=(c>>1)^((0u-(c&1))&0xedb88320);}return ~c;}
static EFI_DEVICE_PATH_PROTOCOL *FileDevicePath(EFI_HANDLE H,CHAR16 *P){return NULL;}
static unsigned packets,bad,fail_at,watchdogs,tpl;
static UINT32 packet_lba[8],packet_bytes[8];
static const UINT8 *read_image;static UINTN read_image_bytes;
typedef struct {VENDOR_DEVICE_PATH Vendor;EFI_DEVICE_PATH_PROTOCOL End;} TEST_DEVICE_PATH;
typedef struct {TEST_DEVICE_PATH Path;EFI_PARTITION_INFO_PROTOCOL Pi;EFI_BLOCK_IO_MEDIA Media;EFI_BLOCK_IO_PROTOCOL Bio;} TEST_PARTITION;
static TEST_PARTITION test_partitions[128];static EFI_HANDLE test_handles[128];
static EFI_HANDLE located_parent=(EFI_HANDLE)(uintptr_t)0x1234;
static UINTN test_child_count,test_located_count,test_fail_handle=MAX_UINTN;
static EFI_GUID *test_fail_protocol;static EFI_STATUS test_install_status,test_connect_status,test_locate_status;
static EFI_STATUS test_disconnect_status,test_uninstall_status;static unsigned test_install_calls,test_connect_calls,test_disconnect_calls,test_uninstall_calls;
static BOOLEAN test_disable_transport_on_locate,test_record_write_on_locate;
static void mutate_transport_state(void);
static CHAR8 report_lines[8][80];static unsigned report_count;
static EFI_TPL EFIAPI Raise(EFI_TPL t){assert(t==TPL_NOTIFY&&!tpl);tpl=1;return TPL_APPLICATION;}
static VOID EFIAPI Restore(EFI_TPL t){assert(t==TPL_APPLICATION&&tpl);tpl=0;}
static EFI_STATUS EFIAPI Install(EFI_HANDLE *H,...){
  va_list ap;EFI_GUID *G;test_install_calls++;if(EFI_ERROR(test_install_status))return test_install_status;
  va_start(ap,H);while((G=va_arg(ap,EFI_GUID *))!=NULL){(void)va_arg(ap,VOID *);}va_end(ap);
  *H=located_parent;return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI Connect(EFI_HANDLE H,EFI_HANDLE *Driver,EFI_DEVICE_PATH_PROTOCOL *Remaining,BOOLEAN Recursive){
  assert(H==located_parent&&Driver==NULL&&Remaining==NULL&&!Recursive);test_connect_calls++;return test_connect_status;
}
static EFI_STATUS EFIAPI Disconnect(EFI_HANDLE H,EFI_HANDLE Driver,EFI_HANDLE Child){
  assert(H==located_parent&&Driver==NULL&&Child==NULL);test_disconnect_calls++;return test_disconnect_status;
}
static EFI_STATUS EFIAPI Uninstall(EFI_HANDLE H,...){
  va_list ap;EFI_GUID *G;assert(H==located_parent);test_uninstall_calls++;
  va_start(ap,H);while((G=va_arg(ap,EFI_GUID *))!=NULL){(void)va_arg(ap,VOID *);}va_end(ap);
  return test_uninstall_status;
}
static EFI_STATUS EFIAPI Locate(EFI_LOCATE_SEARCH_TYPE SearchType,EFI_GUID *Protocol,VOID *Key,UINTN *Count,EFI_HANDLE **Handles){
  assert(SearchType==ByProtocol);
  assert(Protocol==&gEfiPartitionInfoProtocolGuid&&Key==NULL);if(EFI_ERROR(test_locate_status))return test_locate_status;
  mutate_transport_state();
  *Count=test_located_count;*Handles=malloc(*Count*sizeof(**Handles));assert(*Handles||!*Count);
  if(*Count)memcpy(*Handles,test_handles,*Count*sizeof(**Handles));return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI Handle(EFI_HANDLE H,EFI_GUID *Protocol,VOID **Interface){
  UINTN I;for(I=0;I<test_child_count;I++)if(H==test_handles[I])break;
  if(I==test_child_count)return EFI_NOT_FOUND;
  if(I==test_fail_handle&&Protocol==test_fail_protocol)return EFI_DEVICE_ERROR;
  if(Protocol==&gEfiDevicePathProtocolGuid)*Interface=&test_partitions[I].Path.Vendor;
  else if(Protocol==&gEfiPartitionInfoProtocolGuid)*Interface=&test_partitions[I].Pi;
  else if(Protocol==&gEfiBlockIoProtocolGuid)*Interface=&test_partitions[I].Bio;
  else return EFI_UNSUPPORTED;
  return EFI_SUCCESS;
}
static EFI_BOOT_SERVICES bs={.RaiseTPL=Raise,.RestoreTPL=Restore,.InstallMultipleProtocolInterfaces=Install,
  .ConnectController=Connect,.DisconnectController=Disconnect,.LocateHandleBuffer=Locate,
  .HandleProtocol=Handle,.UninstallMultipleProtocolInterfaces=Uninstall};
static EFI_BOOT_SERVICES *gBS=&bs;
static void MmioWrite32(UINTN a,UINT32 v){assert(a==0x1c00a008&&v==0x1971);watchdogs++;}
static UINT64 GetPerformanceCounter(void){return 1;}
static UINT64 GetTimeInNanoSecond(UINT64 n){return n;}
static void BootWatchdogFeed(void){MmioWrite32(0x1c00a008,0x1971);}
static UINTN AsciiSPrint(CHAR8 *Out,UINTN Size,const CHAR8 *Format,...){va_list ap;int N;va_start(ap,Format);N=vsnprintf((char*)Out,Size,(const char*)Format,ap);va_end(ap);return N<0?0:(UINTN)N;}
static EFI_STATUS Label(EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop,UINTN Y,CONST CHAR8 *Text){(void)Gop;(void)Y;if(report_count<8)snprintf((char*)report_lines[report_count++],sizeof(report_lines[0]),"%s",Text);return EFI_SUCCESS;}
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsReadCommand.h"
/* Host shims for the EDK2 BaseLib helpers used by UfsCopy/UfsBlockIo. */
static UINT32 ReadUnaligned32(CONST UINT32 *p){UINT32 v;memcpy(&v,p,sizeof v);return v;}
static void WriteUnaligned32(VOID *p,UINT32 v){memcpy(p,&v,sizeof v);}
static void MemoryFence(void){__sync_synchronize();}
static BOOLEAN mUfsBootStarted;
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsCopy.h"
static BOOLEAN UfsProbePacket(const UINT8 *q,UINT32 n){
 UINT8 *r=(void*)0x44471080,*d=(void*)0x44472000;
 assert(tpl && DegasUfsReadValid(q,n));
 UINT32 l=((UINT32)q[18]<<24)|((UINT32)q[19]<<16)|((UINT32)q[20]<<8)|q[21];
 assert(packets<8);packet_lba[packets]=l;packet_bytes[packets]=n;packets++;
 memset(r,0,64);
  if(read_image){assert((UINT64)l*4096+n<=read_image_bytes);memcpy(d,read_image+(UINTN)l*4096,n);}
  else for(unsigned j=0;j<n/4096;j++)memset(d+j*4096,(UINT8)(l+j),4096);
 r[0]=0x21;r[2]=2;r[3]=q[3];
 if(packets==fail_at){
  if(bad==1)r[3]^=1;
  if(bad==2){r[1]=0x20;r[15]=1;}
  if(bad==4)r[7]=2;
  if(bad==5)r[0]=0x36;
  return bad!=3;
 }
 return TRUE;
}
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsBlockIo.h"
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsFileTest.h"
static UINT8 slot_image[11 * 4096];
static unsigned slot_writes;
static BOOLEAN slot_write_ok;
static BOOLEAN UfsWriteMisc(CONST UINT8 *Block){
  if(!slot_write_ok)return FALSE;
  memcpy(slot_image + 10 * 4096, Block, 4096);
  slot_writes++;
  return TRUE;
}
static void mutate_transport_state(void){
  if(test_disable_transport_on_locate)mUfsActive=FALSE;
  if(test_record_write_on_locate)mUfsWriteAttempts++;
}
static void init(unsigned b){
  memset(&mUfsMedia,0,sizeof mUfsMedia);mUfsMedia.MediaId=2;mUfsMedia.LastBlock=DEGAS_UFS_LAST_LBA;
 mUfsMedia.MediaPresent=TRUE;mUfsMedia.ReadOnly=TRUE;mUfsMedia.BlockSize=4096;mUfsMedia.IoAlign=1;
  mUfsActive=TRUE;mUfsReads=mUfsWriteAttempts=packets=watchdogs=tpl=0;bad=b;fail_at=1;read_image=NULL;read_image_bytes=0;
  test_child_count=test_located_count=0;test_fail_handle=MAX_UINTN;test_fail_protocol=NULL;
  test_disable_transport_on_locate=test_record_write_on_locate=FALSE;
  test_install_status=test_connect_status=test_locate_status=test_disconnect_status=test_uninstall_status=EFI_SUCCESS;
  test_install_calls=test_connect_calls=test_disconnect_calls=test_uninstall_calls=0;
 memset(packet_lba,0,sizeof packet_lba);memset(packet_bytes,0,sizeof packet_bytes);
}
static UINT8 test_disk[6*4096];
static EFI_PARTITION_ENTRY test_entries[89];
static void setup_publication(UINTN ChildCount){
  memset(test_disk,0,sizeof(test_disk));memset(test_entries,0,sizeof(test_entries));
  for(UINTN I=0;I<89;I++){
    EFI_PARTITION_ENTRY *E=&test_entries[I];TEST_PARTITION *P=&test_partitions[I];
    E->PartitionTypeGUID.Data1=(UINT32)I+1;E->UniquePartitionGUID.Data1=(UINT32)I+101;
    E->StartingLBA=8+I*0x100;E->EndingLBA=E->StartingLBA+0xff;
    memcpy(&test_disk[2*4096+I*sizeof(*E)],E,sizeof(*E));
    memset(P,0,sizeof(*P));P->Path.Vendor=mUfsPath.Vendor;
    P->Path.End.Type=END_DEVICE_PATH_TYPE;P->Path.End.SubType=END_ENTIRE_DEVICE_PATH_SUBTYPE;
    P->Path.End.Length[0]=4;P->Pi.Type=PARTITION_TYPE_GPT;P->Pi.Info.Gpt=*E;
    P->Media.MediaId=2;P->Media.MediaPresent=TRUE;P->Media.ReadOnly=TRUE;P->Media.LogicalPartition=TRUE;
    P->Media.BlockSize=4096;P->Media.LastBlock=E->EndingLBA-E->StartingLBA;
    P->Bio.Media=&P->Media;
    test_handles[I]=(EFI_HANDLE)(uintptr_t)(0x2000+I*16);
  }
  mUfsGptHeader.NumberOfPartitionEntries=89;mUfsGptHeader.SizeOfPartitionEntry=sizeof(EFI_PARTITION_ENTRY);
  mUfsGptHeader.PartitionEntryLBA=2;mUfsGptHeader.PartitionEntryArrayCRC32=UfsCrc32((volatile UINT8*)test_entries,sizeof(test_entries));
  test_child_count=MIN(ChildCount,90);test_located_count=test_child_count;
  if(test_child_count==90){
    memset(&test_partitions[89],0,sizeof(test_partitions[89]));
    test_partitions[89].Path.Vendor=mUfsPath.Vendor;test_partitions[89].Path.Vendor.Guid.Data1^=1;
    test_partitions[89].Pi.Type=PARTITION_TYPE_GPT;test_handles[89]=(EFI_HANDLE)(uintptr_t)0x3000;
  }
  read_image=test_disk;read_image_bytes=sizeof(test_disk);
}
static void reset_service_stats(void){
  test_install_calls=test_connect_calls=test_disconnect_calls=test_uninstall_calls=0;
  test_install_status=test_connect_status=test_locate_status=test_disconnect_status=test_uninstall_status=EFI_SUCCESS;
  test_fail_handle=MAX_UINTN;test_fail_protocol=NULL;
}
static void test_publication_success(void){
  init(0);setup_publication(90);reset_service_stats();
  assert(UfsBlockIoTest(TRUE));assert(mUfsBlockStage==0&&mUfsBlockStatus==EFI_SUCCESS);
  assert(mUfsBlockDeclared==89&&mUfsBlockExpected==89&&mUfsBlockFound==89&&mUfsBlockHandles==90);
  assert(test_install_calls==1&&test_connect_calls==1&&!test_disconnect_calls&&!test_uninstall_calls&&mUfsActive);
  report_count=0;UfsBlockIoReport(NULL);assert(report_count==8&&strstr((char*)report_lines[0],"STAGE 00"));
}
static void test_publication_failures(void){
  // Entry-array read and CRC failures occur before protocol publication.
  init(3);setup_publication(89);
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==2&&mUfsBlockStatus==EFI_DEVICE_ERROR);
  assert(!test_install_calls&&mUfsBlockExpected==MAX_UINT32);
  init(0);setup_publication(89);test_disk[2*4096]^=1;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==3&&mUfsBlockStatus==EFI_CRC_ERROR);
  assert(!test_install_calls&&mUfsBlockExpected==MAX_UINT32);
  // Parent install fails before any protocol handle exists.
  init(0);setup_publication(89);reset_service_stats();test_install_status=EFI_ACCESS_DENIED;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==4&&mUfsBlockStatus==EFI_ACCESS_DENIED);
  assert(!test_disconnect_calls&&!test_uninstall_calls&&mUfsBlockExpected==89);
  // Connect failure remains the primary error even when both cleanup operations fail.
  init(0);setup_publication(89);reset_service_stats();test_connect_status=EFI_NOT_FOUND;
  test_disconnect_status=EFI_DEVICE_ERROR;test_uninstall_status=EFI_ACCESS_DENIED;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==5&&mUfsBlockStatus==EFI_NOT_FOUND);
  assert(mUfsBlockCleanupDone&&mUfsBlockDisconnectStatus==EFI_DEVICE_ERROR&&mUfsBlockUninstallStatus==EFI_ACCESS_DENIED);
  // PartitionDxe exposes fewer children than the GPT declares as active.
  init(0);setup_publication(88);reset_service_stats();test_disconnect_status=EFI_DEVICE_ERROR;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==11&&mUfsBlockStatus==EFI_NOT_FOUND);
  assert(mUfsBlockFound==88&&mUfsBlockExpected==89&&mUfsBlockHandles==88&&mUfsBlockDisconnectStatus==EFI_DEVICE_ERROR);
  // A failed PartitionInfo open is stage 7; a non-GPT instance is also rejected there.
  init(0);setup_publication(89);reset_service_stats();test_fail_handle=4;test_fail_protocol=&gEfiPartitionInfoProtocolGuid;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==7&&mUfsBlockStatus==EFI_DEVICE_ERROR&&mUfsBlockIndex==4);
  init(0);setup_publication(89);reset_service_stats();test_partitions[4].Pi.Type=PARTITION_TYPE_MBR;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==7&&mUfsBlockStatus==EFI_UNSUPPORTED);
  // Exact on-disk entry matching is checked before opening the child BlockIo.
  init(0);setup_publication(89);reset_service_stats();test_partitions[4].Pi.Info.Gpt.StartingLBA++;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==8&&mUfsBlockStatus==EFI_NOT_FOUND&&mUfsBlockIndex==4);
  // A child BlockIo protocol lookup failure is separately identifiable.
  init(0);setup_publication(89);reset_service_stats();test_fail_handle=7;test_fail_protocol=&gEfiBlockIoProtocolGuid;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==9&&mUfsBlockStatus==EFI_DEVICE_ERROR&&mUfsBlockIndex==7);
  // Child media invariants and parent protocol discovery are independently covered.
  init(0);setup_publication(89);reset_service_stats();test_partitions[6].Media.ReadOnly=FALSE;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==10&&mUfsBlockStatus==EFI_COMPROMISED_DATA&&mUfsBlockIndex==6);
  init(0);setup_publication(89);reset_service_stats();test_partitions[6].Bio.Media=NULL;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==10&&mUfsBlockStatus==EFI_COMPROMISED_DATA&&mUfsBlockIndex==6);
  init(0);setup_publication(89);reset_service_stats();test_locate_status=EFI_NOT_FOUND;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==6&&mUfsBlockStatus==EFI_NOT_FOUND);
  // State changes detected after child enumeration have their own diagnostic stage.
  init(0);setup_publication(89);reset_service_stats();test_disable_transport_on_locate=TRUE;
  // The Locate mock mutates the actual firmware globals at enumeration time.
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==12&&mUfsBlockStatus==EFI_DEVICE_ERROR);
  init(0);setup_publication(89);reset_service_stats();test_record_write_on_locate=TRUE;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==12&&mUfsBlockStatus==EFI_WRITE_PROTECTED);
  // An early malformed geometry failure does not print a misleading active count.
  init(0);setup_publication(89);reset_service_stats();mUfsGptHeader.SizeOfPartitionEntry=64;
  assert(!UfsBlockIoTest(TRUE));assert(mUfsBlockStage==1&&mUfsBlockExpected==MAX_UINT32);
  report_count=0;UfsBlockIoReport(NULL);assert(report_count==8&&strstr((char*)report_lines[2],"EXPECT UNKNOWN")&&strstr((char*)report_lines[4],"INDEX UNKNOWN"));
}
static void test_partition_entry_search(void){
 EFI_PARTITION_ENTRY entries[128];BOOLEAN seen[128]={0};EFI_PARTITION_ENTRY candidate;
 memset(entries,0,sizeof entries);memset(&candidate,0,sizeof candidate);
 for(unsigned i=0;i<89;i++){
  entries[i].PartitionTypeGUID.Data1=i+1;
  entries[i].StartingLBA=0x100+i*0x100;
  entries[i].EndingLBA=entries[i].StartingLBA+0x7f;
 }
 entries[100].PartitionTypeGUID.Data1=0xfeed;
 candidate=entries[88];
 assert(UfsFindPartitionEntry(entries,seen,89,&candidate)==88);
 seen[88]=TRUE;
 assert(UfsFindPartitionEntry(entries,seen,89,&candidate)==89);
 candidate=entries[100];
 assert(UfsFindPartitionEntry(entries,seen,89,&candidate)==89);
}
static void content(const UINT8 *b,unsigned blocks,UINT32 lba){
 for(unsigned j=0;j<blocks;j++)for(unsigned k=0;k<4096;k++)assert(b[j*4096+k]==(UINT8)(lba+j));
}
static void untouched(const UINT8 *b,unsigned n){for(unsigned i=0;i<n;i++)assert(b[i]==0xa5);}
static void slot_setup(CHAR8 suffix,UINT8 tries,UINT8 current_ok,UINT8 other_ok){
  UINT8 *C=slot_image + 10 * 4096 + 2048;
  UINT32 crc;
  init(0);
  memset(slot_image,0,sizeof slot_image);
  C[0]='_';C[1]=(UINT8)suffix;C[2]=0;C[3]=0;
  C[4]='B';C[5]='C';C[6]='A';C[7]='B'; /* 0x42414342 little-endian */
  C[8]=1;C[9]=2;
  if(suffix=='a'){C[16]=15;C[17]=tries;C[18]=current_ok;C[19]=15;C[20]=7;C[21]=other_ok;}
  else {C[16]=15;C[17]=7;C[18]=other_ok;C[19]=15;C[20]=tries;C[21]=current_ok;}
  crc=UfsCrc32((volatile UINT8 *)C,28);memcpy(C+28,&crc,4);
  mBcbValid=TRUE;mUfsBootStarted=TRUE;mUfsActive=TRUE;
  mMiscLba=10;mMiscBlocks=1;
  mBootALba=20;mBootABlocks=2;mBootBLba=30;mBootBBlocks=2;
  mBootSlot=(CHAR16)suffix;mBootSlotSuccessful=current_ok;
  mBootLba=suffix=='a'?20:30;mBootBlocks=2;
  read_image=slot_image;read_image_bytes=sizeof slot_image;
  slot_writes=0;slot_write_ok=TRUE;
}
static void test_slot_tick(void){
  UINT8 bcb[4096];
  slot_setup('b',3,0,1);memcpy(bcb,slot_image+10*4096,4096);
  UfsSlotTick(bcb);
  assert(slot_writes==1&&bcb[2048+1]=='b'&&bcb[2048+20]==2&&mBootLba==30);
  slot_setup('b',0,0,1);memcpy(bcb,slot_image+10*4096,4096);
  UfsSlotTick(bcb);
  assert(slot_writes==1&&bcb[2048+1]=='a'&&mBootLba==20&&mBootBlocks==2);
  slot_setup('b',0,1,1);memcpy(bcb,slot_image+10*4096,4096);
  UfsSlotTick(bcb);
  assert(slot_writes==0&&mBootLba==30);
  slot_setup('b',0,0,1);slot_write_ok=FALSE;memcpy(bcb,slot_image+10*4096,4096);
  UfsSlotTick(bcb);
  assert(!slot_write_ok&&slot_image[10*4096+2048+1]=='b'&&mBootLba==30);
}
int main(void){
  assert(mmap((void*)0x44470000,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)0x44470000);
  test_publication_success();test_publication_failures();test_partition_entry_search();
  UINT8 b[29*4096+32];init(0);
 assert(UfsBioRead(&mUfsBio,2,0,8192,b+1)==EFI_SUCCESS);assert(packets==1&&b[1]==0&&b[4097]==1&&watchdogs==1&&!tpl);
  assert(UfsBioRead(&mUfsBio,2,DEGAS_UFS_LAST_LBA,4096,b)==EFI_SUCCESS);assert(b[0]==255);
 unsigned p=packets;
 assert(UfsBioRead(&mUfsBio,3,0,4096,b)==EFI_MEDIA_CHANGED);
 assert(UfsBioRead(&mUfsBio,2,0,4095,b)==EFI_BAD_BUFFER_SIZE);
 assert(UfsBioRead(&mUfsBio,2,0,4096,NULL)==EFI_INVALID_PARAMETER);
  assert(UfsBioRead(&mUfsBio,2,DEGAS_UFS_LAST_LBA,8192,b)==EFI_INVALID_PARAMETER);
 assert(UfsBioRead(&mUfsBio,2,~(EFI_LBA)0,4096,b)==EFI_INVALID_PARAMETER);
 assert(UfsBioRead(&mUfsBio,2,(EFI_LBA)DEGAS_UFS_LAST_LBA+1,4096,b)==EFI_INVALID_PARAMETER);
 assert(UfsBioRead(NULL,2,0,4096,b)==EFI_INVALID_PARAMETER);
 assert(UfsBioRead(&mUfsBio,2,0,0,NULL)==EFI_SUCCESS);
 assert(UfsBioWrite(&mUfsBio,2,0,4096,b)==EFI_WRITE_PROTECTED);assert(packets==p&&mUfsWriteAttempts==1&&!tpl);
 // Exercise every caller alignment through the real copy helper and batched read.
 for(unsigned offset=0;offset<16;offset++){
  init(0);memset(b,0xa5,sizeof b);
  assert(UfsBioRead(&mUfsBio,2,123,29*4096,b+offset)==EFI_SUCCESS);
  assert(packets==3&&watchdogs==3&&!tpl&&mUfsActive);
  assert(packet_lba[0]==123&&packet_lba[1]==137&&packet_lba[2]==151);
  assert(packet_bytes[0]==57344&&packet_bytes[1]==57344&&packet_bytes[2]==4096);
  content(b+offset,29,123);untouched(b,offset);untouched(b+offset+29*4096,sizeof b-offset-29*4096);
 }
 init(0);memset(b,0xa5,sizeof b);
 assert(UfsBioRead(&mUfsBio,2,DEGAS_UFS_LAST_LBA-28,29*4096,b+1)==EFI_SUCCESS);
 assert(packets==3&&packet_lba[2]==DEGAS_UFS_LAST_LBA&&packet_bytes[2]==4096);
 content(b+1,29,DEGAS_UFS_LAST_LBA-28);assert(b[0]==0xa5&&b[29*4096+1]==0xa5);
 init(0);assert(FileRead(&mFileBio,3,0,4096,b)==EFI_SUCCESS);
 assert(FileRead(&mFileBio,3,8191,4096,b)==EFI_SUCCESS);assert(packets==2);
 assert(FileRead(&mFileBio,3,8191,8192,b)==EFI_INVALID_PARAMETER);
 assert(FileRead(&mFileBio,3,8192,4096,b)==EFI_INVALID_PARAMETER);
 assert(FileRead(&mFileBio,3,~(EFI_LBA)0,4096,b)==EFI_INVALID_PARAMETER);
 assert(FileRead(&mFileBio,2,0,4096,b)==EFI_MEDIA_CHANGED);assert(packets==2);
 for(unsigned k=1;k<=5;k++){
  init(k);memset(b,0xa5,sizeof b);
  assert(UfsBioRead(&mUfsBio,2,0,4096,b)==EFI_DEVICE_ERROR);assert(!mUfsActive&&!tpl&&packets==1&&!watchdogs);
  untouched(b,sizeof b);
  assert(UfsBioRead(&mUfsBio,2,1,4096,b)==EFI_DEVICE_ERROR);assert(packets==1);
  // A rejected second chunk must preserve completed output and the unread tail.
  init(k);fail_at=2;memset(b,0xa5,sizeof b);
  assert(UfsBioRead(&mUfsBio,2,123,29*4096,b+1)==EFI_DEVICE_ERROR);
  assert(!mUfsActive&&!tpl&&packets==2&&watchdogs==1);
  content(b+1,14,123);assert(b[0]==0xa5);untouched(b+1+14*4096,sizeof b-1-14*4096);
  assert(UfsBioRead(&mUfsBio,2,0,4096,b)==EFI_DEVICE_ERROR&&packets==2);
 }
 test_slot_tick();
 assert(munmap((void*)0x44470000,65536)==0);
  puts("PASS: BlockIO batching/alignment/read-only plus publication stages 1-12, EFI statuses, cleanup and 89 GPT children, A/B tick");
 return 0;
}
