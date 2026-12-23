// SPDX-License-Identifier: MPL-2.0
//
// Do NOT modify or remove this copyright and license
//
// Copyright (c) 2012-2026 Seagate Technology LLC and/or its Affiliates, All Rights Reserved
//
// This software is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.
//
// ******************************************************************************************
//

#include "bit_manip.h"
#include "code_attributes.h"
#include "common_types.h"
#include "error_translation.h"
#include "io_utils.h"
#include "math_utils.h"
#include "memory_safety.h"
#include "precision_timer.h"
#include "string_utils.h"
#include "type_conversion.h"

#include "zoned_operations.h"

#define ZONE_DESCRIPTOR_LENGTH 64

//! \def MAX_ZONE_DESCRIPTOR_COUNT
//! \brief This is the maximum number of zone descriptors that can be returned in a single report zones command.
//! This is based on a UINT32_MAX reporting length divided by the 64 bytes per zone descriptor.
#define MAX_ZONE_DESCRIPTOR_COUNT UINT32_C(67108863)

M_PARAM_RO(1)
M_PARAM_WO(4)
OPENSEA_OPERATIONS_API eReturnValues get_Number_Of_Zones(const tDevice* M_NONNULL device,
                                                         eZoneReportingOptions    reportingOptions,
                                                         uint64_t                 startingLBA,
                                                         uint32_t* M_NONNULL      numberOfMatchingZones)
{
    eReturnValues ret = SUCCESS;

    if (numberOfMatchingZones == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }

    DECLARE_ZERO_INIT_ARRAY(uint8_t, reportZones, LEGACY_DRIVE_SEC_SIZE);
    uint32_t zoneListLength = UINT32_C(0);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        ret = ata_Report_Zones_Ext(device, reportingOptions, false, 1, startingLBA, reportZones, LEGACY_DRIVE_SEC_SIZE);
        zoneListLength = M_BytesTo4ByteValue(reportZones[3], reportZones[2], reportZones[1], reportZones[0]);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = scsi_Report_Zones(device, reportingOptions, false, LEGACY_DRIVE_SEC_SIZE, startingLBA, reportZones);
        zoneListLength = M_BytesTo4ByteValue(reportZones[0], reportZones[1], reportZones[2], reportZones[3]);
    }
    else
    {
        return NOT_SUPPORTED;
    }
    if (ret != SUCCESS)
    {
        return ret;
    }
    *numberOfMatchingZones = zoneListLength / ZONE_DESCRIPTOR_LENGTH;
    return SUCCESS;
}

M_PARAM_RO(1)
M_PARAM_WO(5)
OPENSEA_OPERATIONS_API eReturnValues get_Zone_Descriptors(const tDevice* M_NONNULL    device,
                                                          eZoneReportingOptions       reportingOptions,
                                                          uint64_t                    startingLBA,
                                                          uint32_t                    numberOfZoneDescriptors,
                                                          ptrZoneDescriptor M_NONNULL zoneDescriptors)
{
    eReturnValues ret                = SUCCESS;
    uint8_t*      reportZones        = M_NULLPTR;
    uint32_t      sectorCount        = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE) / 512;
    uint32_t      dataBytesToRequest = numberOfZoneDescriptors * UINT32_C(64);

    if (sectorCount == 0)
    {
        if (VERBOSITY_QUIET < device->deviceVerbosity)
        {
            print_str("Unable to find a suitable transfer size for this device. Aborting the pull.\n");
        }
        return TRANSFER_SIZE_UNAVAILABLE;
    }

    if (zoneDescriptors == M_NULLPTR || numberOfZoneDescriptors == UINT32_C(0))
    {
        return BAD_PARAMETER;
    }

    reportZones =
        M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE * uint32_to_sizet(sectorCount),
                                                         sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (reportZones == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    // need to break this into chunks to pull.
    uint64_t nextZoneLBA = startingLBA;
    uint64_t zoneMaxLBA  = return_Device_MaxLba(device); // start with this...change later.
    uint32_t zoneIter    = UINT32_C(0);
    for (uint32_t pullIter = UINT32_C(0); pullIter < dataBytesToRequest;
         pullIter += (sectorCount * LEGACY_DRIVE_SEC_SIZE - ZONE_DESCRIPTOR_LENGTH))
    {
        uint32_t localListLength = UINT32_C(0);
        if ((pullIter + (sectorCount * LEGACY_DRIVE_SEC_SIZE)) > dataBytesToRequest)
        {
            sectorCount = (dataBytesToRequest - pullIter + ZONE_DESCRIPTOR_LENGTH + (LEGACY_DRIVE_SEC_SIZE - 1)) /
                          LEGACY_DRIVE_SEC_SIZE; // rounds to nearest 512B
        }
        if (get_Device_DriveType(device) == ATA_DRIVE)
        {
            ret             = ata_Report_Zones_Ext(device, reportingOptions, true,
                                                   C_CAST(uint16_t, M_Min(dataBytesToRequest / LEGACY_DRIVE_SEC_SIZE, sectorCount)),
                                                   nextZoneLBA, reportZones, (LEGACY_DRIVE_SEC_SIZE * sectorCount));
            localListLength = M_BytesTo4ByteValue(reportZones[3], reportZones[2], reportZones[1], reportZones[0]);
            zoneMaxLBA      = M_BytesTo8ByteValue(reportZones[15], reportZones[14], reportZones[13], reportZones[12],
                                                  reportZones[11], reportZones[10], reportZones[9], reportZones[8]);
        }
        else if (get_Device_DriveType(device) == SCSI_DRIVE)
        {
            ret = scsi_Report_Zones(device, reportingOptions, true, (LEGACY_DRIVE_SEC_SIZE * sectorCount), nextZoneLBA,
                                    reportZones);
            localListLength = M_BytesTo4ByteValue(reportZones[0], reportZones[1], reportZones[2], reportZones[3]);
            zoneMaxLBA      = M_BytesTo8ByteValue(reportZones[8], reportZones[9], reportZones[10], reportZones[11],
                                                  reportZones[12], reportZones[13], reportZones[14], reportZones[15]);
        }
        else
        {
            safe_free_aligned(&reportZones);
            return NOT_SUPPORTED;
        }
        if (ret != SUCCESS)
        {
            return ret;
        }
        // fill in the returned zones.
        for (uint32_t byteIter = ZONE_DESCRIPTOR_LENGTH;
             zoneIter < numberOfZoneDescriptors && byteIter <= localListLength &&
             byteIter < (LEGACY_DRIVE_SEC_SIZE * sectorCount);
             ++zoneIter, byteIter += ZONE_DESCRIPTOR_LENGTH)
        {
            zoneDescriptors[zoneIter].descriptorValid = true;
            zoneDescriptors[zoneIter].zoneType        = C_CAST(eZoneType, M_Nibble0(reportZones[byteIter + 0]));
            zoneDescriptors[zoneIter].zoneCondition   = C_CAST(eZoneCondition, M_Nibble1(reportZones[byteIter + 1]));
            zoneDescriptors[zoneIter].predictedUnRecErrBit = reportZones[byteIter + 1] & BIT2;
            zoneDescriptors[zoneIter].nonseqBit            = reportZones[byteIter + 1] & BIT1;
            zoneDescriptors[zoneIter].resetBit             = reportZones[byteIter + 1] & BIT0;
            // zone length
            zoneDescriptors[zoneIter].zoneLength =
                M_BytesTo8ByteValue(reportZones[byteIter + 8], reportZones[byteIter + 9], reportZones[byteIter + 10],
                                    reportZones[byteIter + 11], reportZones[byteIter + 12], reportZones[byteIter + 13],
                                    reportZones[byteIter + 14], reportZones[byteIter + 15]);
            // zone start lba
            zoneDescriptors[zoneIter].zoneStartingLBA =
                M_BytesTo8ByteValue(reportZones[byteIter + 16], reportZones[byteIter + 17], reportZones[byteIter + 18],
                                    reportZones[byteIter + 19], reportZones[byteIter + 20], reportZones[byteIter + 21],
                                    reportZones[byteIter + 22], reportZones[byteIter + 23]);
            // write pointer lba
            zoneDescriptors[zoneIter].writePointerLBA =
                M_BytesTo8ByteValue(reportZones[byteIter + 24], reportZones[byteIter + 25], reportZones[byteIter + 26],
                                    reportZones[byteIter + 27], reportZones[byteIter + 28], reportZones[byteIter + 29],
                                    reportZones[byteIter + 30], reportZones[byteIter + 31]);
            // byte swap for ATA because of endianness differences
            if (get_Device_DriveType(device) == ATA_DRIVE)
            {
                // byte swap the zone length, start lba, and write pointer lba. All other fields match SCSI
                byte_Swap_64(&zoneDescriptors[zoneIter].zoneLength);
                byte_Swap_64(&zoneDescriptors[zoneIter].zoneStartingLBA);
                byte_Swap_64(&zoneDescriptors[zoneIter].writePointerLBA);
            }
        }
        // now that we are here, go to the last zone and get the LBA and length to figure out what to request next.
        if (zoneIter == UINT32_C(0))
        {
            // the drive returned no zones for this pull (past the end of the zone list), so there is
            // nothing to advance from. Without this guard, `zoneIter - 1` wraps to 0xFFFFFFFF and
            // reads outside the caller's zone descriptor array.
            break;
        }
        nextZoneLBA = zoneDescriptors[zoneIter - 1].zoneStartingLBA +
                      zoneDescriptors[zoneIter - 1].zoneLength; // plus 1 to go into the next zone.
        if (nextZoneLBA > zoneMaxLBA)
        {
            break;
        }
    }
    safe_free_aligned(&reportZones);
    return SUCCESS;
}

static void print_Zone_Descriptor(zoneDescriptor zoneDescriptor)
{
    if (zoneDescriptor.descriptorValid)
    {
#define ZONE_TYPE_STRING_LENGTH 27
        DECLARE_ZERO_INIT_ARRAY(char, zoneTypeString, ZONE_TYPE_STRING_LENGTH);
        switch (zoneDescriptor.zoneType)
        {
        case ZONE_TYPE_CONVENTIONAL:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "CONV"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        case ZONE_TYPE_SEQUENTIAL_WRITE_REQUIRED:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "SWR"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        case ZONE_TYPE_SEQUENTIAL_WRITE_PREFERRED:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "SWP"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        case ZONE_TYPE_SEQUENTIAL_OR_BEFORE_REQUIRED:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "SOBR"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        case ZONE_TYPE_GAP:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "GAP"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        case ZONE_TYPE_RESERVED:
        default:
            if (0 != safe_strcpy(zoneTypeString, ZONE_TYPE_STRING_LENGTH, "RESV"))
                M_UNLIKELY
                {
                    perror("Error writing zone type");
                }
            break;
        }
#define ZONE_CONDITION_STRING_LENGTH 18
        DECLARE_ZERO_INIT_ARRAY(char, zoneCondition, ZONE_CONDITION_STRING_LENGTH);
        switch (zoneDescriptor.zoneCondition)
        {
        case ZONE_CONDITION_NOT_WRITE_POINTER:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Not Write Pointer"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_EMPTY:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Empty"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_IMLICITLY_OPENED:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Implicitly Opened"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_EXPLICITYLE_OPENED:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Explicitly Opened"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_CLOSED:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Closed"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_INACTIVE:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Inactive"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_READ_ONLY:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Read Only"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_FULL:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Full"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        case ZONE_CONDITION_OFFLINE:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Offline"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        default:
            if (0 != safe_strcpy(zoneCondition, ZONE_CONDITION_STRING_LENGTH, "Reserved"))
                M_UNLIKELY
                {
                    perror("Error writing zone condition");
                }
            break;
        }
#define ZONE_ATTR_OTHER_FLAGS_LENGTH 4
        DECLARE_ZERO_INIT_ARRAY(char, otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH);
        if (zoneDescriptor.resetBit)
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "R"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        else
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "-"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        if (zoneDescriptor.nonseqBit)
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "N"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        else
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "-"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        if (zoneDescriptor.predictedUnRecErrBit)
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "P"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        else
        {
            if (0 != safe_strcat(otherFlags, ZONE_ATTR_OTHER_FLAGS_LENGTH, "-"))
                M_UNLIKELY
                {
                    perror("Error concatenating zoned descriptor flags");
                }
        }
        // zone start and WP LBA could be at max FFFFFFFFFFFFh which is 15 digits in decimal
        // typical zone length is 524288 (256MiB) which is 6 digits, and +1 in case extend in future
        printf("%-4s  %-17s  %-4s  %-15" PRIu64 "  %-7" PRIu64 "  %-15" PRIu64 "\n", zoneTypeString, zoneCondition,
               otherFlags, zoneDescriptor.zoneStartingLBA, zoneDescriptor.zoneLength, zoneDescriptor.writePointerLBA);
    }
}

M_NONNULL_IF_NONZERO_SIZE(3, 2)
M_PARAM_RO_SIZE(3, 2)
OPENSEA_OPERATIONS_API void print_Zone_Descriptors(eZoneReportingOptions        reportingOptions,
                                                   uint32_t                     numberOfZoneDescriptors,
                                                   ptrZoneDescriptor M_NULLABLE zoneDescriptors)
{
    print_str("=======Key======\n");
    print_str("\tZone Type:\n");
    print_str("\t  CONV - Conventional\n");
    print_str("\t  SWP  - Sequential write preferred\n");
    print_str("\t  SWR  - Sequential write required\n");
    print_str("\t  SOBR - Sequential or before required\n");
    print_str("\t  GAP  - Gap\n");
    print_str("\t  RESV - Reserved\n");
    print_str("\tAttributes:\n");
    print_str("\t  R - RESET bit, RWP Recommended\n");
    print_str("\t  N - NON_SEQ bit, Non-Sequential Write Resources Active\n");
    print_str("\t  P - PREDICTED UNRECOVERED ERRORS bit, Predicted Unrecovered Errors Present\n");
    print_str("--------------------------------------------------------------------------------\n");
#define SHOWING_ZONES_STRING_LENGTH 40
    errno_t showingzoneserror = 0;
    DECLARE_ZERO_INIT_ARRAY(char, showingZones, SHOWING_ZONES_STRING_LENGTH);
    switch (reportingOptions)
    {
    case ZONE_REPORT_LIST_ALL_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "All Zones");
        break;
    case ZONE_REPORT_LIST_EMPTY_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Empty Zones");
        break;
    case ZONE_REPORT_LIST_IMPLICIT_OPEN_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Implicitly Open Zones");
        break;
    case ZONE_REPORT_LIST_EXPLICIT_OPEN_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Explicitly Open Zones");
        break;
    case ZONE_REPORT_LIST_CLOSED_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Closed Zones");
        break;
    case ZONE_REPORT_LIST_FULL_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Full Zones");
        break;
    case ZONE_REPORT_LIST_READ_ONLY_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Read Only Zones");
        break;
    case ZONE_REPORT_LIST_OFFLINE_ZONES:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Offline Zones");
        break;
    case ZONE_REPORT_LIST_ZONES_WITH_RESET_SET_TO_ONE:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Reset Recommended Zones");
        break;
    case ZONE_REPORT_LIST_ZONES_WITH_NON_SEQ_SET_TO_ONE:
        showingzoneserror =
            safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Non-Sequential Resource Active Zones");
        break;
    case ZONE_REPORT_LIST_ALL_ZONES_THAT_ARE_NOT_WRITE_POINTERS:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Not Write Pointer Zones");
        break;
    default:
        showingzoneserror = safe_strcpy(showingZones, SHOWING_ZONES_STRING_LENGTH, "Unknown/Reserved Zones");
        break;
    }
    if (showingzoneserror != 0)
        M_UNLIKELY
        {
            perror("Error copying zone reporting options string");
        }

    printf("\n===%s===\n", showingZones);

    printf("%-4s  %-17s  %-4s  %-15s  %-7s  %-15s\n", "Type", "Zone Condition", "Attr", "Start LBA", "Length",
           "Write Pointer");
    if (zoneDescriptors == M_NULLPTR || numberOfZoneDescriptors == 0)
    {
        printf("%-4s  %-17s  %-4s  %-15s  %-7s  %-15s\n", "N/A", "N/A", "N/A", "N/A", "N/A", "N/A");
    }
    else
    {
        for (uint32_t zoneIter = UINT32_C(0); zoneIter < numberOfZoneDescriptors; ++zoneIter)
        {
            print_Zone_Descriptor(zoneDescriptors[zoneIter]);
        }
    }
}
