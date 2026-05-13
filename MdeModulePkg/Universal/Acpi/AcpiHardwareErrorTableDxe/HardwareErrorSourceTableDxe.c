/** @file
  This module installs ACPI Hardware Error Source Table (HEST)

  Copyright (c) 2026, Qualcomm Technologies, Inc. and/or its subsidiaries.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Uefi.h>

#include <IndustryStandard/Acpi.h>

#include <Protocol/AcpiTable.h>

#include <Guid/EventGroup.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/SafeIntLib.h>
#include <Library/BaseRiscVSbiLib.h>

#include <Library/DxeRiscvMpxy.h>
#include <Library/DxeRasAgentClient.h>

EFI_EVENT  mHestReadyToBootEvent;
UINTN      mHestTableKey = 0;

#define STATUS_BLOCK_SIZE  1024

#define HEST_TO_BASE_ERROR_STRUCTURE(_table)                            \
  (EFI_ACPI_6_5_GENERIC_HARDWARE_ERROR_SOURCE_VERSION_2_STRUCTURE *)    \
    ((UINT8 *)(_table) +                                                \
     sizeof (EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_HEADER));

//
// ACPI Hardware Error Source Table template
//
EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_HEADER  mHestTemplate = {
  {
    EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_SIGNATURE,
    sizeof (EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_HEADER),
    EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_REVISION, // Revision
    0x00,                                              // Checksum will be updated at runtime
    //
    // It is expected that these values will be updated at EntryPoint.
    //
    { 0x00 },   // OEM ID is a 6 bytes long field
    0x00,       // OEM Table ID(8 bytes long)
    0x00,       // OEM Revision
    0x00,       // Creator ID
    0x00,       // Creator Revision
  },
  0             // Number of error source
};

/**
  Notify function for event group EFI_EVENT_GROUP_READY_TO_BOOT. This is used to
  install the Hardware Error Source Table.

  @param[in]  Event   The Event that is being processed.
  @param[in]  Context The Event Context.

**/
VOID
EFIAPI
HestReadyToBootEventNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                                                      Status;
  EFI_ACPI_TABLE_PROTOCOL                                         *AcpiTableProtocol;
  EFI_ACPI_DESCRIPTION_HEADER                                     *Header;
  VOID                                                            *ErrDesc;
  UINT32                                                          NumSources;
  UINT32                                                          *ErrSources;
  UINT32                                                          ErrDescSize;
  INTN                                                            Index;
  INTN                                                            ChannelIndex;
  VOID                                                            *HestTable;
  UINT32                                                          HestPages, HestTableSize;
  UINTN                                                           DescriptorType;
  EFI_ACPI_6_5_GENERIC_HARDWARE_ERROR_SOURCE_VERSION_2_STRUCTURE  *BaseErrSrcStructure;
  EFI_ACPI_6_5_GENERIC_HARDWARE_ERROR_SOURCE_VERSION_2_STRUCTURE  *TmpErrSrc;
  UINT32                                                          RasAgentChannelIds[MAX_RAS_AGENTS];
  UINT32                                                          NumChannelIds;

  NumChannelIds = 0;
  Header        = &mHestTemplate.Header;

  //
  // Get ACPI Table protocol.
  //
  Status = gBS->LocateProtocol (
                  &gEfiAcpiTableProtocolGuid,
                  NULL,
                  (VOID **)&AcpiTableProtocol
                  );
  if (EFI_ERROR (Status)) {
    return;
  }

  // Initialize the RAS agent client library.
  Status = RacInit ();
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "Failed to initialize RAS agent client.\n"
      ));
    return;
  }

  Status = RacGetRasAgentMpxyChannelId (
             MAX_RAS_AGENTS,
             &RasAgentChannelIds[0],
             &NumChannelIds
             );

  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "Failed to get RAS Agent channel IDs\n"
      ));
    return;
  }

  mHestTemplate.ErrorSourceCount = 0;

  for (ChannelIndex = 0; ChannelIndex < NumChannelIds; ChannelIndex++) {
    Status = RacOpenRasAgentChannel (
               RasAgentChannelIds[ChannelIndex]
               );

    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "Failed to open RAS agent channel 0x%x\n",
        RasAgentChannelIds[ChannelIndex]
        ));
      return;
    }

    // Fetch the number of hardware error sources available
    Status = RacGetNumberErrorSources (
               RasAgentChannelIds[ChannelIndex],
               &NumSources
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "Failed to get number of error sources for channel ID 0x%x\n",
        RasAgentChannelIds[ChannelIndex]
        ));
      return;
    }

    mHestTemplate.ErrorSourceCount += NumSources;
  }

  DEBUG ((
    DEBUG_INFO,
    "Number of Error Source across all RAS agent: %u\n",
    mHestTemplate.ErrorSourceCount
    ));

  // Allocate memory for all the error source descriptors
  HestTableSize = sizeof (mHestTemplate) +
                  sizeof (EFI_ACPI_6_5_GENERIC_HARDWARE_ERROR_SOURCE_VERSION_2_STRUCTURE)
                  * mHestTemplate.ErrorSourceCount;
  HestPages = EFI_SIZE_TO_PAGES (HestTableSize);
  HestTable = AllocateAlignedPages (HestPages, 4096);

  if (HestTable == NULL) {
    DEBUG ((
      DEBUG_ERROR,
      "Failed to allocate memory for HEST table\n"
      ));
    return;
  }

  CopyMem (HestTable, &mHestTemplate, sizeof (mHestTemplate));

  TmpErrSrc = BaseErrSrcStructure = HEST_TO_BASE_ERROR_STRUCTURE (HestTable);

  for (ChannelIndex = 0; ChannelIndex < NumChannelIds; ChannelIndex++) {
    // Fetch the unique source ID for each error source.
    Status = RacGetErrorSourceIDList (
               RasAgentChannelIds[ChannelIndex],
               &ErrSources,
               &NumSources
               );
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "Failed to get number of error sources for channel 0x%lx\n",
        RasAgentChannelIds[ChannelIndex]
        ));
      goto ErrorOut;
    }

    for (Index = 0; Index < NumSources; Index++) {
      Status = RacGetErrorSourceDescriptor (
                 RasAgentChannelIds[ChannelIndex],
                 ErrSources[Index],
                 &DescriptorType,
                 &ErrDesc,
                 &ErrDescSize
                 );
      if (EFI_ERROR (Status)) {
        DEBUG ((
          DEBUG_ERROR,
          "Failed to get error source descriptor for Channel 0x%x\n",
          RasAgentChannelIds[ChannelIndex]
          ));
        goto ErrorOut;
      }

      ASSERT (DescriptorType == DtGhesV2);

      CopyMem (TmpErrSrc, ErrDesc, ErrDescSize);
      TmpErrSrc++;
    }
  }

  for (ChannelIndex = 0; ChannelIndex < NumChannelIds; ChannelIndex++) {
    RacOpenRasAgentChannel (RasAgentChannelIds[ChannelIndex]);
  }

  Header         = &((EFI_ACPI_6_5_HARDWARE_ERROR_SOURCE_TABLE_HEADER *)HestTable)->Header;
  Header->Length = HestTableSize;
  //
  // Update Checksum in Hest Table
  //
  Header->Checksum = 0;
  Header->Checksum =
    CalculateCheckSum8 (
      (UINT8 *)&HestTable,
      HestTableSize
      );

  //
  // Publish Hardware Error Source Table
  //
  Status = AcpiTableProtocol->InstallAcpiTable (
                                AcpiTableProtocol,
                                HestTable,
                                HestTableSize,
                                &mHestTableKey
                                );

ErrorOut:
  FreeAlignedPages (HestTable, HestPages);
}

/**
  The module Entry Point of the Hardware Error Source Table DXE driver.

  @param[in]  ImageHandle    The firmware allocated handle for the EFI image.
  @param[in]  SystemTable    A pointer to the EFI System Table.

  @retval EFI_SUCCESS    The entry point is executed successfully.
  @retval Other          Some error occurs when executing this entry point.

**/
EFI_STATUS
EFIAPI
HardwareErrorSourceDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Header;

  //
  // Update Header fields of HEST
  //
  Header = &mHestTemplate.Header;
  ZeroMem (Header->OemId, sizeof (Header->OemId));
  CopyMem (
    Header->OemId,
    PcdGetPtr (PcdAcpiDefaultOemId),
    MIN (PcdGetSize (PcdAcpiDefaultOemId), sizeof (Header->OemId))
    );

  WriteUnaligned64 (&Header->OemTableId, PcdGet64 (PcdAcpiDefaultOemTableId));
  Header->OemRevision     = PcdGet32 (PcdAcpiDefaultOemRevision);
  Header->CreatorId       = PcdGet32 (PcdAcpiDefaultCreatorId);
  Header->CreatorRevision = PcdGet32 (PcdAcpiDefaultCreatorRevision);

  //
  // Register notify function to install HEST on ReadyToBoot Event.
  //
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  HestReadyToBootEventNotify,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &mHestReadyToBootEvent
                  );
  ASSERT_EFI_ERROR (Status);

  return Status;
}
