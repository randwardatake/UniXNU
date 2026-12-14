/** @file
  UniXNUDxe: registers the UniXNU application in this firmware volume
  as the first boot option.

  Only standard UEFI variables are used (Boot####, BootOrder). On platforms
  whose variable store is RAM-backed the option is simply re-created on every
  boot.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Guid/GlobalVariable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#define OPTION_ATTRIBUTES  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

//
// Optional data of the boot option; the application treats it as "started
// by firmware". Keep in sync with UniXNU.c.
//
STATIC CONST CHAR16  mFirmwareMarker[] = L"unixnu:firmware";
STATIC CONST CHAR16  mDescription[]    = L"UniXNU";

//
// DIAG2 SD-PROBE (diagnostic build only, remove after the SD investigation):
// logs whether the SdccDxe gate GUID b8cd6c00-40a6-7855-1cad-0da12edc5b57 is
// present at UniXNUDxe dispatch time, signals the gSdCardInitGuid event the
// SdccDxe entry point registers for, and dumps BlockIo/SimpleFileSystem
// handles with their device paths so a missing SD handle is visible in
// mu-log.bin (DBGC ring) even when SdccDxe itself stays silent.
//
STATIC EFI_GUID  mSdccGateGuid = {
  0xb8cd6c00, 0x40a6, 0x7855, { 0x1c, 0xad, 0x0d, 0xa1, 0x2e, 0xdc, 0x5b, 0x57 }
};
STATIC EFI_GUID  mSdCardInitGuidDiag = {
  0xb7972c36, 0x8a4c, 0x4a56, { 0x8b, 0x02, 0x11, 0x59, 0xb5, 0x2d, 0x4b, 0xfb }
};
STATIC EFI_EVENT  mSdProbeEvent;

STATIC
VOID
SdProbeNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  DEBUG ((DEBUG_ERROR, "SD-PROBE: SdCardInit event received\n"));
}

STATIC
VOID
SdProbe (
  VOID
  )
{
  EFI_STATUS  Status;
  VOID        *Interface;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  CHAR16      *Text;

  Status = gBS->LocateProtocol (&mSdccGateGuid, NULL, &Interface);
  DEBUG ((DEBUG_ERROR, "SD-PROBE: b8cd locate status %r\n", Status));

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  SdProbeNotify,
                  NULL,
                  &mSdCardInitGuidDiag,
                  &mSdProbeEvent
                  );
  DEBUG ((DEBUG_ERROR, "SD-PROBE: CreateEventEx SdCardInit status %r\n", Status));
  if (!EFI_ERROR (Status)) {
    Status = gBS->SignalEvent (mSdProbeEvent);
    DEBUG ((DEBUG_ERROR, "SD-PROBE: SignalEvent status %r\n", Status));
    gBS->CloseEvent (mSdProbeEvent);
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  DEBUG ((DEBUG_ERROR, "SD-PROBE: BlockIo count %u status %r\n", (UINT32)Count, Status));
  if (!EFI_ERROR (Status)) {
    for (Index = 0; Index < Count; Index++) {
      Text = ConvertDevicePathToText (DevicePathFromHandle (Handles[Index]), FALSE, FALSE);
      DEBUG ((DEBUG_ERROR, "SD-PROBE: BlockIo[%u] handle %p path %s\n", (UINT32)Index, Handles[Index], Text));
      if (Text != NULL) {
        FreePool (Text);
      }
    }

    FreePool (Handles);
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  DEBUG ((DEBUG_ERROR, "SD-PROBE: SimpleFileSystem count %u status %r\n", (UINT32)Count, Status));
  if (!EFI_ERROR (Status)) {
    for (Index = 0; Index < Count; Index++) {
      Text = ConvertDevicePathToText (DevicePathFromHandle (Handles[Index]), FALSE, FALSE);
      DEBUG ((DEBUG_ERROR, "SD-PROBE: SFS[%u] handle %p path %s\n", (UINT32)Index, Handles[Index], Text));
      if (Text != NULL) {
        FreePool (Text);
      }
    }

    FreePool (Handles);
  }
}

STATIC
BOOLEAN
FvHasFile (
  IN EFI_HANDLE      Handle,
  IN CONST EFI_GUID  *File
  )
{
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *Fv;
  EFI_FV_FILETYPE                Type;
  EFI_FV_FILE_ATTRIBUTES         Attributes;
  UINT32                         AuthStatus;
  UINTN                          Size;

  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv))) {
    return FALSE;
  }

  return !EFI_ERROR (Fv->ReadFile (Fv, File, NULL, &Size, &Type, &Attributes, &AuthStatus));
}

//
// Device path of the application file: our own FV first, then any FV.
//
STATIC
EFI_DEVICE_PATH_PROTOCOL *
FindApplication (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_LOADED_IMAGE_PROTOCOL          *Loaded;
  CONST EFI_GUID                     *File;
  EFI_HANDLE                         Fv;
  EFI_HANDLE                         *Handles;
  UINTN                              Count;
  UINTN                              Index;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  Node;

  File = (CONST EFI_GUID *)PcdGetPtr (PcdUniXNUApplicationFile);
  Fv   = NULL;
  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) &&
      FvHasFile (Loaded->DeviceHandle, File))
  {
    Fv = Loaded->DeviceHandle;
  }

  if ((Fv == NULL) &&
      !EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &Count, &Handles)))
  {
    for (Index = 0; Index < Count && Fv == NULL; Index++) {
      if (FvHasFile (Handles[Index], File)) {
        Fv = Handles[Index];
      }
    }

    FreePool (Handles);
  }

  if ((Fv == NULL) || (DevicePathFromHandle (Fv) == NULL)) {
    return NULL;
  }

  EfiInitializeFwVolDevicepathNode (&Node, File);
  return AppendDevicePathNode (DevicePathFromHandle (Fv), (EFI_DEVICE_PATH_PROTOCOL *)&Node);
}

//
// Serialize an EFI_LOAD_OPTION (UEFI spec 3.1.3).
//
STATIC
VOID *
BuildLoadOption (
  IN  EFI_DEVICE_PATH_PROTOCOL  *Path,
  OUT UINTN                     *Size
  )
{
  UINTN  PathSize;
  UINT8  *Option;
  UINT8  *P;

  PathSize = GetDevicePathSize (Path);
  *Size    = sizeof (UINT32) + sizeof (UINT16) + sizeof (mDescription) + PathSize + sizeof (mFirmwareMarker);
  Option   = AllocateZeroPool (*Size);
  if (Option == NULL) {
    return NULL;
  }

  P = Option;
  WriteUnaligned32 ((UINT32 *)P, LOAD_OPTION_ACTIVE);
  P += sizeof (UINT32);
  WriteUnaligned16 ((UINT16 *)P, (UINT16)PathSize);
  P += sizeof (UINT16);
  CopyMem (P, mDescription, sizeof (mDescription));
  P += sizeof (mDescription);
  CopyMem (P, Path, PathSize);
  P += PathSize;
  CopyMem (P, mFirmwareMarker, sizeof (mFirmwareMarker));
  return Option;
}

EFI_STATUS
EFIAPI
UniXNUDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  VOID                      *Option;
  UINTN                     OptionSize;
  UINT16                    *Order;
  UINTN                     OrderSize;
  UINT16                    *NewOrder;
  UINTN                     Index;
  UINTN                     Out;
  UINT16                    Number;
  CHAR16                    Name[sizeof ("Boot####")];
  VOID                      *Existing;
  UINTN                     ExistingSize;
  BOOLEAN                   Found;

  SdProbe ();

  Path = FindApplication (ImageHandle);
  if (Path == NULL) {
    DEBUG ((DEBUG_ERROR, "UniXNUDxe: application %g not found in any FV\n", PcdGetPtr (PcdUniXNUApplicationFile)));
    return EFI_NOT_FOUND;
  }

  Option = BuildLoadOption (Path, &OptionSize);
  FreePool (Path);
  if (Option == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Order     = NULL;
  OrderSize = 0;
  GetEfiGlobalVariable2 (EFI_BOOT_ORDER_VARIABLE_NAME, (VOID **)&Order, &OrderSize);

  //
  // Reuse an identical Boot#### if one exists, otherwise take the lowest
  // free number.
  //
  Found = FALSE;
  for (Index = 0; Index < OrderSize / sizeof (UINT16) && !Found; Index++) {
    UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Order[Index]);
    if (!EFI_ERROR (GetEfiGlobalVariable2 (Name, &Existing, &ExistingSize))) {
      Found = (ExistingSize == OptionSize) && (CompareMem (Existing, Option, OptionSize) == 0);
      if (Found) {
        Number = Order[Index];
      }

      FreePool (Existing);
    }
  }

  if (!Found) {
    for (Number = 0; Number < 0xFFFF; Number++) {
      UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Number);
      if (EFI_ERROR (GetEfiGlobalVariable2 (Name, &Existing, &ExistingSize))) {
        break;
      }

      FreePool (Existing);
    }

    Status = gRT->SetVariable (Name, &gEfiGlobalVariableGuid, OPTION_ATTRIBUTES, OptionSize, Option);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "UniXNUDxe: cannot write %s: %r\n", Name, Status));
      FreePool (Option);
      return Status;
    }
  }

  FreePool (Option);

  //
  // BootOrder = Number, then everything else in its old order.
  //
  NewOrder = AllocatePool (OrderSize + sizeof (UINT16));
  if (NewOrder == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  NewOrder[0] = Number;
  Out         = 1;
  for (Index = 0; Index < OrderSize / sizeof (UINT16); Index++) {
    if (Order[Index] != Number) {
      NewOrder[Out++] = Order[Index];
    }
  }

  Status = gRT->SetVariable (EFI_BOOT_ORDER_VARIABLE_NAME, &gEfiGlobalVariableGuid, OPTION_ATTRIBUTES, Out * sizeof (UINT16), NewOrder);
  DEBUG ((DEBUG_INFO, "UniXNUDxe: Boot%04x first in BootOrder: %r\n", Number, Status));

  FreePool (NewOrder);
  if (Order != NULL) {
    FreePool (Order);
  }

  return Status;
}
