#pragma once

#include <windows.h>

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _UNICODE_STRING {
  USHORT Length;
  USHORT MaximumLength;
  PWSTR  Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

#define OBJ_INHERIT 0x00000002
#define OBJ_CASE_INSENSITIVE 0x00000040

typedef struct _OBJECT_ATTRIBUTES {
  ULONG Length;
  HANDLE RootDirectory;
  PUNICODE_STRING ObjectName;
  ULONG Attributes;
  PVOID SecurityDescriptor;
  PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

typedef struct _D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME {
  WCHAR DeviceName[CCHDEVICENAME];
  D3DKMT_HANDLE hAdapter;
  LUID AdapterLuid;
  UINT VidPnSourceId;
} D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME;

typedef struct _D3DKMT_CLOSEADAPTER
{
  D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;

typedef struct _D3DKMT_CREATEDEVICEFLAGS
{
  UINT LegacyMode : 1;
  UINT RequestVSync : 1;
  UINT DisableGpuTimeout : 1;
  UINT Reserved : 29;
} D3DKMT_CREATEDEVICEFLAGS;

typedef struct _D3DKMT_CREATEDEVICE
{
  union
  {
    D3DKMT_HANDLE hAdapter;
    VOID *pAdapter;
  };
  D3DKMT_CREATEDEVICEFLAGS Flags;
  D3DKMT_HANDLE hDevice;
  VOID *pCommandBuffer;
  UINT CommandBufferSize;
  struct _D3DDDI_ALLOCATIONLIST *pAllocationList;
  UINT AllocationListSize;
  struct _D3DDDI_PATCHLOCATIONLIST *pPatchLocationList;
  UINT PatchLocationListSize;
} D3DKMT_CREATEDEVICE;

typedef struct _D3DKMT_DESTROYDEVICE
{
  D3DKMT_HANDLE hDevice;
} D3DKMT_DESTROYDEVICE;

typedef UINT D3DDDI_VIDEO_PRESENT_SOURCE_ID;

typedef enum _D3DKMT_VIDPNSOURCEOWNER_TYPE
{
  D3DKMT_VIDPNSOURCEOWNER_UNOWNED = 0,
  D3DKMT_VIDPNSOURCEOWNER_SHARED = 1,
  D3DKMT_VIDPNSOURCEOWNER_EXCLUSIVE = 2,
  D3DKMT_VIDPNSOURCEOWNER_EXCLUSIVEGDI = 3,
  D3DKMT_VIDPNSOURCEOWNER_EMULATED = 4,
} D3DKMT_VIDPNSOURCEOWNER_TYPE;

typedef struct _D3DKMT_SETVIDPNSOURCEOWNER
{
  D3DKMT_HANDLE hDevice;
  const D3DKMT_VIDPNSOURCEOWNER_TYPE *pType;
  const D3DDDI_VIDEO_PRESENT_SOURCE_ID *pVidPnSourceId;
  UINT VidPnSourceCount;
} D3DKMT_SETVIDPNSOURCEOWNER;

typedef enum _D3DKMT_ESCAPETYPE
{
  D3DKMT_ESCAPE_SET_PRESENT_RECT_WINE = 0x80000001,
} D3DKMT_ESCAPETYPE;

typedef struct _D3DDDI_ESCAPEFLAGS
{
  union
  {
    struct
    {
      UINT HardwareAccess :1;
      UINT Reserved       :31;
    };
    UINT Value;
  };
} D3DDDI_ESCAPEFLAGS;

typedef struct _D3DKMT_ESCAPE
{
  D3DKMT_HANDLE      hAdapter;
  D3DKMT_HANDLE      hDevice;
  D3DKMT_ESCAPETYPE  Type;
  D3DDDI_ESCAPEFLAGS Flags;
  void              *pPrivateDriverData;
  UINT               PrivateDriverDataSize;
  D3DKMT_HANDLE      hContext;
} D3DKMT_ESCAPE;

typedef struct _D3DKMT_CREATEDCFROMMEMORY
{
  void         *pMemory;
  UINT          Format; /* D3DDDIFORMAT */
  UINT          Width;
  UINT          Height;
  UINT          Pitch;
  HDC           hDeviceDc;
  PALETTEENTRY *pColorTable;
  HDC           hDc;
  HANDLE        hBitmap;
} D3DKMT_CREATEDCFROMMEMORY;

typedef struct _D3DKMT_DESTROYDCFROMMEMORY
{
  HDC    hDc;
  HANDLE hBitmap;
} D3DKMT_DESTROYDCFROMMEMORY;

// what a shared resource and its keyed mutex need of d3dkmthk.h (mullion_kmt.hpp)

typedef ULONGLONG D3DGPU_VIRTUAL_ADDRESS;

typedef struct _D3DKMT_DESTROYALLOCATION {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hResource;
  const D3DKMT_HANDLE *phAllocationList;
  UINT AllocationCount;
} D3DKMT_DESTROYALLOCATION;

typedef struct _D3DKMT_DESTROYSYNCHRONIZATIONOBJECT {
  D3DKMT_HANDLE hSyncObject;
} D3DKMT_DESTROYSYNCHRONIZATIONOBJECT;

typedef struct _D3DKMT_QUERYRESOURCEINFO {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hGlobalShare;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT TotalPrivateDriverDataSize;
  UINT ResourcePrivateDriverDataSize;
  UINT NumAllocations;
} D3DKMT_QUERYRESOURCEINFO;

typedef struct _D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE {
  D3DKMT_HANDLE hDevice;
  HANDLE hNtHandle;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT TotalPrivateDriverDataSize;
  UINT ResourcePrivateDriverDataSize;
  UINT NumAllocations;
} D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE;

typedef struct _D3DDDI_OPENALLOCATIONINFO2 {
  D3DKMT_HANDLE hAllocation;
  const void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  D3DGPU_VIRTUAL_ADDRESS GpuVirtualAddress;
  ULONG_PTR Reserved[6];
} D3DDDI_OPENALLOCATIONINFO2;

typedef struct _D3DKMT_OPENRESOURCE {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hGlobalShare;
  UINT NumAllocations;
  D3DDDI_OPENALLOCATIONINFO2 *pOpenAllocationInfo2;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  void *pResourcePrivateDriverData;
  UINT ResourcePrivateDriverDataSize;
  void *pTotalPrivateDriverDataBuffer;
  UINT TotalPrivateDriverDataBufferSize;
  D3DKMT_HANDLE hResource;
} D3DKMT_OPENRESOURCE;

typedef struct _D3DKMT_OPENRESOURCEFROMNTHANDLE {
  D3DKMT_HANDLE hDevice;
  HANDLE hNtHandle;
  UINT NumAllocations;
  D3DDDI_OPENALLOCATIONINFO2 *pOpenAllocationInfo2;
  UINT PrivateRuntimeDataSize;
  void *pPrivateRuntimeData;
  UINT ResourcePrivateDriverDataSize;
  void *pResourcePrivateDriverData;
  UINT TotalPrivateDriverDataBufferSize;
  void *pTotalPrivateDriverDataBuffer;
  D3DKMT_HANDLE hResource;
  D3DKMT_HANDLE hKeyedMutex;
  void *pKeyedMutexPrivateRuntimeData;
  UINT KeyedMutexPrivateRuntimeDataSize;
  D3DKMT_HANDLE hSyncObject;
} D3DKMT_OPENRESOURCEFROMNTHANDLE;

typedef enum _D3DKMT_STANDARDALLOCATIONTYPE {
  D3DKMT_STANDARDALLOCATIONTYPE_EXISTINGHEAP = 1,
} D3DKMT_STANDARDALLOCATIONTYPE;

typedef struct _D3DKMT_CREATESTANDARDALLOCATION {
  D3DKMT_STANDARDALLOCATIONTYPE Type;
  union {
    struct {
      SIZE_T Size;
    } ExistingHeapData;
  };
  UINT Flags;
} D3DKMT_CREATESTANDARDALLOCATION;

typedef struct _D3DDDI_ALLOCATIONINFO {
  D3DKMT_HANDLE hAllocation;
  const void *pSystemMem;
  void *pPrivateDriverData;
  UINT PrivateDriverDataSize;
  D3DDDI_VIDEO_PRESENT_SOURCE_ID VidPnSourceId;
  UINT Flags;
} D3DDDI_ALLOCATIONINFO;

typedef struct _D3DKMT_CREATEALLOCATIONFLAGS {
  UINT CreateResource        : 1;
  UINT CreateShared          : 1;
  UINT NonSecure             : 1;
  UINT CreateProtected       : 1;
  UINT RestrictSharedAccess  : 1;
  UINT ExistingSysMem        : 1;
  UINT NtSecuritySharing     : 1;
  UINT ReadOnly              : 1;
  UINT CreateWriteCombined   : 1;
  UINT CreateCached          : 1;
  UINT SwapChainBackBuffer   : 1;
  UINT CrossAdapter          : 1;
  UINT OpenCrossAdapter      : 1;
  UINT PartialSharedCreation : 1;
  UINT Zeroed                : 1;
  UINT WriteWatch            : 1;
  UINT StandardAllocation    : 1;
  UINT ExistingSection       : 1;
  UINT AllowNotZeroed        : 1;
  UINT PhysicallyContiguous  : 1;
  UINT Reserved              : 12;
} D3DKMT_CREATEALLOCATIONFLAGS;

typedef struct _D3DKMT_CREATEALLOCATION {
  D3DKMT_HANDLE hDevice;
  D3DKMT_HANDLE hResource;
  D3DKMT_HANDLE hGlobalShare;
  const void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  D3DKMT_CREATESTANDARDALLOCATION *pStandardAllocation;
  UINT PrivateDriverDataSize;
  UINT NumAllocations;
  D3DDDI_ALLOCATIONINFO *pAllocationInfo;
  D3DKMT_CREATEALLOCATIONFLAGS Flags;
  HANDLE hPrivateRuntimeResourceHandle;
} D3DKMT_CREATEALLOCATION;

typedef struct _D3DKMT_OPENNTHANDLEFROMNAME {
  DWORD dwDesiredAccess;
  OBJECT_ATTRIBUTES *pObjAttrib;
  HANDLE hNtHandle;
} D3DKMT_OPENNTHANDLEFROMNAME;

typedef struct _D3DKMT_CREATEKEYEDMUTEX2 {
  UINT64 InitialValue;
  D3DKMT_HANDLE hSharedHandle;
  D3DKMT_HANDLE hKeyedMutex;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
  UINT Flags; // NtSecuritySharing is bit 0
} D3DKMT_CREATEKEYEDMUTEX2;

typedef struct _D3DKMT_OPENKEYEDMUTEX2 {
  D3DKMT_HANDLE hSharedHandle;
  D3DKMT_HANDLE hKeyedMutex;
  void *pPrivateRuntimeData;
  UINT PrivateRuntimeDataSize;
} D3DKMT_OPENKEYEDMUTEX2;

typedef struct _D3DKMT_DESTROYKEYEDMUTEX {
  D3DKMT_HANDLE hKeyedMutex;
} D3DKMT_DESTROYKEYEDMUTEX;

typedef struct _D3DKMT_ACQUIREKEYEDMUTEX {
  D3DKMT_HANDLE hKeyedMutex;
  UINT64 Key;
  LARGE_INTEGER *pTimeout;
  UINT64 FenceValue;
} D3DKMT_ACQUIREKEYEDMUTEX;

typedef struct _D3DKMT_RELEASEKEYEDMUTEX {
  D3DKMT_HANDLE hKeyedMutex;
  UINT64 Key;
  UINT64 FenceValue;
} D3DKMT_RELEASEKEYEDMUTEX;

extern "C"
{
  DECLSPEC_IMPORT NTSTATUS WINAPI D3DKMTEscape(const D3DKMT_ESCAPE *desc);
  DECLSPEC_IMPORT NTSTATUS WINAPI D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *desc);
  DECLSPEC_IMPORT NTSTATUS WINAPI D3DKMTCreateDCFromMemory(D3DKMT_CREATEDCFROMMEMORY *desc);
  DECLSPEC_IMPORT NTSTATUS WINAPI D3DKMTDestroyDCFromMemory(const D3DKMT_DESTROYDCFROMMEMORY *desc);
}
