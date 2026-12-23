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
// \file depopulate.h
// \brief This file defines the functions for depopulating physical/storage elements on a drive (Remanufacture)

#include "bit_manip.h"
#include "code_attributes.h"
#include "common_types.h"
#include "error_translation.h"
#include "io_utils.h"
#include "math_utils.h"
#include "memory_safety.h"
#include "precision_timer.h"
#include "sleep.h"
#include "string_utils.h"
#include "time_utils.h"
#include "type_conversion.h"

#include "depopulate.h"
#include "logs.h" // To use get_ATA_Log etc.
#include "platform_helper.h"
#include "seagate_operations.h" //Including this so we can read the Seagate vendos specific version stuff and mask it to look like ACS4/SBC4

static bool is_Possible_Invalid_Depop_Time_Value(uint64_t depopTime)
{
    // valid depop times are 0x0000000000000001 to 0x7FFFFFFFFFFFFFFF
    // 0 means "time not reported"
    // Note: ATA allows up to 62 bits to represent depopulation time. SCSI allows 32 bits.
    // It is possible that a translated ATA device will set UINT32_MAX to indicate a depop time longer
    // than is reportable under SCSI, so the UINT32_MAX time is more of a "Longer than can be represented"
    if (depopTime == UINT64_MAX || depopTime == UINT32_MAX || depopTime == 0 || depopTime == UINT16_MAX)
    {
        return true;
    }
    return false;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Depop_Time(const tDevice* M_NONNULL device, uint64_t* M_NONNULL depopulationTime)
{
    eReturnValues ret = SUCCESS;
    uint64_t scsiDepopTime = 0; //local copy will ALWAYS get set to a value!
    DECLARE_ZERO_INIT_ARRAY(uint8_t, blockDeviceCharacteristics, VPD_BLOCK_DEVICE_CHARACTERISTICS_LEN);
    if (depopulationTime != M_NULLPTR)
    {
        *depopulationTime = UINT64_MAX;
    }
    if (SUCCESS == scsi_Inquiry(device, blockDeviceCharacteristics, VPD_BLOCK_DEVICE_CHARACTERISTICS_LEN,
                                BLOCK_DEVICE_CHARACTERISTICS, true, false))
    {
        scsiDepopTime = M_BytesTo4ByteValue(blockDeviceCharacteristics[12], blockDeviceCharacteristics[13],
                                                blockDeviceCharacteristics[14], blockDeviceCharacteristics[15]);
        if (scsiDepopTime > 0)
        {
            if (depopulationTime != M_NULLPTR)
            {
                *depopulationTime = scsiDepopTime;
            }
        }
        else
        {
            ret = NOT_SUPPORTED;
        }
    }
    else
    {
        ret = FAILURE;
    }
    return ret;
}

enum { ATA_DEPOP_FEATURES_VERSION = 1 };

typedef struct
{
    size_t version; //!< set to ATA_DEPOP_FEATURES_VERSION
    size_t size; //!< set to sizeof(tATA_Depop_Features)
    bool valid; //!< indicates if all the following data is valid or not (Did the drive answer?)
    bool removeElementAndTruncateSupported;//!< The Remove Element and Truncate command is supported
    bool getPhysicalElementStatusSupported;//!< The Get Physical Element Status command is supported
    bool repopulateElementsSupported;//!< The Repopulate Elements command is supported
    bool removeElementAndModifyZonesSupported;//!< The Remove Element and Modify Zones command is supported
    bool reserved6;//!< Reserved for future use
    bool reserved7;//!< Reserved for future use
    bool reserved8;//!< Reserved for future use
    uint64_t depopulationTime;//!< The depopulation time reported by the drive. If UINT64_MAX, then a time was not reported, but the feature is supported.
} tATA_Depop_Features;

M_PARAM_RO(1)
static M_INLINE bool validate_ATA_Depop_Features_Input(tATA_Depop_Features* M_NONNULL depopFeatures)
{
    bool valid = false;
    if (depopFeatures != M_NULLPTR)
    {
        // Note: If future updates are made, need to allow backwards compatibility with down-revision versions of the structure.
        // Forward compatibility requires at least same offsets and sizes for existing fields.
        // Since this is internal at this time, not worrying about this. - TJE
        valid = M_ToBool(depopFeatures->version == ATA_DEPOP_FEATURES_VERSION && depopFeatures->size == sizeof(tATA_Depop_Features));
    }
    return valid;
}

M_PARAM_WO(1)
static M_INLINE void initialize_ATA_Depop_Features_Output(tATA_Depop_Features* M_NONNULL depopFeatures)
{
    if (depopFeatures != M_NULLPTR)
    {
        depopFeatures->valid = false;
        depopFeatures->removeElementAndTruncateSupported = false;
        depopFeatures->getPhysicalElementStatusSupported = false;
        depopFeatures->repopulateElementsSupported = false;
        depopFeatures->removeElementAndModifyZonesSupported = false;
        depopFeatures->reserved6 = false;
        depopFeatures->reserved7 = false;
        depopFeatures->reserved8 = false;
        depopFeatures->depopulationTime = 0;
    }
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_ATA_Depop_Features(const tDevice * M_NONNULL device, tATA_Depop_Features* M_NONNULL depopFeatures)
{
    eReturnValues ret = SUCCESS;
    if (!depopFeatures)
    {
        ret = BAD_PARAMETER;
    }
    else if (validate_ATA_Depop_Features_Input(depopFeatures))
    {
        // support is listed in the ID Data log, supported capabilities page
        DECLARE_ZERO_INIT_ARRAY(uint8_t, supportedCapabilities, ATA_LOG_PAGE_LEN_BYTES);
        initialize_ATA_Depop_Features_Output(depopFeatures);
        if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_IDENTIFY_DEVICE_DATA,
                                                 ATA_ID_DATA_LOG_SUPPORTED_CAPABILITIES, supportedCapabilities,
                                                 ATA_LOG_PAGE_LEN_BYTES, 0))
        {
            uint64_t supportedCapabilitiesQWord0 = M_BytesTo8ByteValue(
                supportedCapabilities[7], supportedCapabilities[6], supportedCapabilities[5], supportedCapabilities[4],
                supportedCapabilities[3], supportedCapabilities[2], supportedCapabilities[1], supportedCapabilities[0]);
            if (supportedCapabilitiesQWord0 & BIT63 && get_8bit_range_uint64(supportedCapabilitiesQWord0, 23, 16) ==
                                                           0x03) // make sure required bits/fields are there...checking
                                                                 // for bit63 to be 1 and page number to be 3
            {
                depopFeatures->valid = true;
                uint64_t supportedCapabilitiesQWord18 = M_BytesTo8ByteValue(
                    supportedCapabilities[159], supportedCapabilities[158], supportedCapabilities[157],
                    supportedCapabilities[156], supportedCapabilities[155], supportedCapabilities[154],
                    supportedCapabilities[153], supportedCapabilities[152]);
                if (supportedCapabilitiesQWord18 & BIT63) // making sure this is set for "validity"
                {
                    if (supportedCapabilitiesQWord18 & BIT0)
                    {
                        depopFeatures->removeElementAndTruncateSupported = true;
                    }
                    if (supportedCapabilitiesQWord18 & BIT1)
                    {
                        depopFeatures->getPhysicalElementStatusSupported = true;
                    }
                    if (supportedCapabilitiesQWord18 & BIT2)
                    {
                        depopFeatures->repopulateElementsSupported = true;
                    }
                }
                // get depopulation execution time
                uint64_t supportedCapabilitiesQWord19 = M_BytesTo8ByteValue(
                    supportedCapabilities[167], supportedCapabilities[166], supportedCapabilities[165],
                    supportedCapabilities[164], supportedCapabilities[163], supportedCapabilities[162],
                    supportedCapabilities[161], supportedCapabilities[160]);
                if (supportedCapabilitiesQWord19 & BIT63) // check for validity
                {
                    depopFeatures->depopulationTime = supportedCapabilitiesQWord19 & UINT64_C(0x7FFFFFFFFFFFFFFF);
                }
                else
                {
                    depopFeatures->depopulationTime =
                        UINT64_MAX; // so we can set the timeout on the command or say "time not reported"
                }
            }
            if (get_Device_Zoned_Type(device) == ZONED_TYPE_HOST_MANAGED || get_Device_Zoned_Type(device) == ZONED_TYPE_HOST_AWARE)
            {
                explicit_zeroes(supportedCapabilities, SIZE_OF_STACK_ARRAY(supportedCapabilities));
                if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_IDENTIFY_DEVICE_DATA,
                                                        ATA_ID_DATA_LOG_ZONED_DEVICE_INFORMATION, supportedCapabilities,
                                                        ATA_LOG_PAGE_LEN_BYTES, 0))
                {
                    uint64_t zsupportedCapabilitiesQWord0 = M_BytesTo8ByteValue(
                        supportedCapabilities[7], supportedCapabilities[6], supportedCapabilities[5], supportedCapabilities[4],
                        supportedCapabilities[3], supportedCapabilities[2], supportedCapabilities[1], supportedCapabilities[0]);
                    if (zsupportedCapabilitiesQWord0 & BIT63 &&
                        get_8bit_range_uint64(zsupportedCapabilitiesQWord0, 23, 16) ==
                            ATA_ID_DATA_LOG_ZONED_DEVICE_INFORMATION) // make sure required bits/fields are there...checking for
                                                                    // bit63 to be 1 and page number to be 9
                    {
                        uint64_t zsupportedCapabilitiesQWord1 =
                            M_BytesTo8ByteValue(supportedCapabilities[15], supportedCapabilities[14], supportedCapabilities[13],
                                                supportedCapabilities[12], supportedCapabilities[11], supportedCapabilities[10],
                                                supportedCapabilities[9], supportedCapabilities[8]);
                        if (zsupportedCapabilitiesQWord1 & BIT63) // making sure this is set for "validity"
                        {
                            if (zsupportedCapabilitiesQWord1 & BIT1)
                            {
                                depopFeatures->valid = true;
                                depopFeatures->removeElementAndModifyZonesSupported = true;
                            }
                        }
                    }
                }
            }
        }
        else
        {
            // valid to false here
            depopFeatures->valid = false;
            ret = NOT_SUPPORTED;
        }
    }
    return ret;
}

enum { SCSI_DEPOP_FEATURES_VERSION = 1 };

typedef struct
{
    size_t version; //!< set to SCSI_DEPOP_FEATURES_VERSION
    size_t size; //!< set to sizeof(tSCSI_Depop_Features)
    bool valid; //!< indicates if all the following data is valid or not (Did the drive answer any of our requests?)
    bool cmdSupportValid; //!< indicates if the command support information is valid (eSCSICmdSupport types). In some states, the drive may not respond with any data telling us which commands are supported.
    bool depopulationTimeValid; //!< indicates if the depopulation time information is valid. In some states, the drive may not report a depopulation time.
    bool reserved4; //!< reserved for future use
    eSCSICmdSupport removeElementAndTruncateSupported;//!< The Remove Element and Truncate command is supported
    eSCSICmdSupport getPhysicalElementStatusSupported;//!< The Get Physical Element Status command is supported
    eSCSICmdSupport repopulateElementsSupported;//!< The Repopulate Elements command is supported
    eSCSICmdSupport removeElementAndModifyZonesSupported;//!< The Remove Element and Modify Zones command is supported
    uint64_t depopulationTime;//!< The depopulation time reported by the drive. If UINT64_MAX, then a time was not reported, but the feature is supported.
} tSCSI_Depop_Features;

M_PARAM_RO(1)
static M_INLINE bool validate_SCSI_Depop_Features_Input(tSCSI_Depop_Features* M_NONNULL depopFeatures)
{
    bool valid = false;
    if (depopFeatures != M_NULLPTR)
    {
        // Note: If future updates are made, need to allow backwards compatibility with down-revision versions of the structure.
        // Forward compatibility requires at least same offsets and sizes for existing fields.
        // Since this is internal at this time, not worrying about this. - TJE
        valid = M_ToBool(depopFeatures->version == SCSI_DEPOP_FEATURES_VERSION && depopFeatures->size == sizeof(tSCSI_Depop_Features));
    }
    return valid;
}

M_PARAM_WO(1)
static M_INLINE void initialize_SCSI_Depop_Features_Output(tSCSI_Depop_Features* M_NONNULL depopFeatures)
{
    if (depopFeatures != M_NULLPTR)
    {
        depopFeatures->valid = false;
        depopFeatures->removeElementAndTruncateSupported = SCSI_CMD_SUPPORT_UNKNOWN;
        depopFeatures->getPhysicalElementStatusSupported = SCSI_CMD_SUPPORT_UNKNOWN;
        depopFeatures->repopulateElementsSupported = SCSI_CMD_SUPPORT_UNKNOWN;
        depopFeatures->removeElementAndModifyZonesSupported = SCSI_CMD_SUPPORT_UNKNOWN;
        depopFeatures->depopulationTime = 0;
    }
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_SCSI_Depop_Command_Support_All(const tDevice * M_NONNULL device, tSCSI_Depop_Features* M_NONNULL depopFeatures)
{
    eReturnValues ret = SUCCESS;
    if (depopFeatures == M_NULLPTR)
    {
        ret = BAD_PARAMETER;
    }
    else
    {
        uint32_t datalen = 4096;
        uint8_t* reportAllOps = safe_calloc_aligned(datalen, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device));
        if (reportAllOps == M_NULLPTR)
        {
            return MEMORY_FAILURE;
        }
        ret = scsi_Report_Supported_Operation_Codes(device, false, REPORT_ALL, 0, 0, datalen, reportAllOps);
        if (ret == SUCCESS)
        {
            // go through the report and find the depop related ops/service actions
            uint32_t dataLength = bytes_To_Uint32(reportAllOps[0], reportAllOps[1], reportAllOps[2], reportAllOps[3]);
            if (dataLength >= UINT32_C(0xFFFFFFFC))
            {
                // This should not ever happen!
                // but guard against this case just in case something provides this response
                safe_free_aligned(&reportAllOps);
                return FAILURE;
            }
            if ((dataLength + 4) > datalen)
            {
                //realloc and reread
                uint8_t* newReportAllOps = safe_calloc_aligned(dataLength + 4, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device));
                if (newReportAllOps != M_NULLPTR)
                {
                    safe_free_aligned(&reportAllOps);
                    reportAllOps = newReportAllOps;
                    datalen = dataLength + 4;
                    ret = scsi_Report_Supported_Operation_Codes(device, false, REPORT_ALL, 0, 0, datalen, reportAllOps);
                    if (ret != SUCCESS)
                    {
                        safe_free_aligned(&reportAllOps);
                        return ret;
                    }
                    dataLength = bytes_To_Uint32(reportAllOps[0], reportAllOps[1], reportAllOps[2], reportAllOps[3]);
                    if (dataLength >= UINT32_C(0xFFFFFFFC) || (dataLength + 4) > datalen)
                    {
                        // Rerequest should have gotten all of the original data we needed...it should not have gotten larger
                        // This will not try again and will exit with a failure instead.
                        safe_free_aligned(&reportAllOps);
                        return FAILURE;
                    }
                }
                else
                {
                    safe_free_aligned(&reportAllOps);
                    return MEMORY_FAILURE;
                }
            }
            uint32_t offset = 4;
            uint32_t responseEnd = dataLength + 4;
            bool truncated = false;

            while (offset < responseEnd)
            {
                /* Ensure the complete 8-byte base descriptor is present. */
                if (responseEnd - offset < 8)
                {
                    truncated = true;
                    break;
                }
                uint8_t opCode = reportAllOps[offset];
                uint16_t serviceAction = bytes_To_Uint16(reportAllOps[offset + 2], reportAllOps[offset + 3]);
                bool serviceActionValid = reportAllOps[offset + 5] & BIT0;
                bool cdlp = reportAllOps[offset + 5] & BIT1;
                uint32_t increment = 8;
                if (cdlp)
                {
                    increment = 20;
                }
                if (responseEnd - offset < increment)
                {
                    truncated = true;
                    break;
                }
                if (0x9E == opCode)
                {
                    if (serviceActionValid)
                    {
                        if (serviceAction == 0x17)
                        {
                            depopFeatures->valid = true;
                            depopFeatures->getPhysicalElementStatusSupported = SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
                        }
                        else if (serviceAction == 0x18)
                        {
                            depopFeatures->valid = true;
                            depopFeatures->removeElementAndTruncateSupported = SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
                        }
                        else if (serviceAction == 0x19)
                        {
                            depopFeatures->valid = true;
                            depopFeatures->repopulateElementsSupported = SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
                        }
                        else if (serviceAction == 0x1A)
                        {
                            depopFeatures->valid = true;
                            depopFeatures->removeElementAndModifyZonesSupported = SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
                            break; // reported in order, so this is the last one that could show up
                        }
                    }
                }
                offset += increment;
            }
            if (!truncated)
            {
                if (depopFeatures->getPhysicalElementStatusSupported == SCSI_CMD_SUPPORT_UNKNOWN)
                {
                    depopFeatures->getPhysicalElementStatusSupported = SCSI_CMD_SUPPORT_NOT_SUPPORTED;
                }
                if (depopFeatures->removeElementAndTruncateSupported == SCSI_CMD_SUPPORT_UNKNOWN)
                {
                    depopFeatures->removeElementAndTruncateSupported = SCSI_CMD_SUPPORT_NOT_SUPPORTED;
                }
                if (depopFeatures->repopulateElementsSupported == SCSI_CMD_SUPPORT_UNKNOWN)
                {
                    depopFeatures->repopulateElementsSupported = SCSI_CMD_SUPPORT_NOT_SUPPORTED;
                }
                if (depopFeatures->removeElementAndModifyZonesSupported == SCSI_CMD_SUPPORT_UNKNOWN)
                {
                    depopFeatures->removeElementAndModifyZonesSupported = SCSI_CMD_SUPPORT_NOT_SUPPORTED;
                }
            }
            else
            {
                ret = FAILURE;
            }
        }
        else if (is_Invalid_Opcode(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
        {
            ret = NOT_SUPPORTED;
        }
        // TODO: Other error states
        safe_free_aligned(&reportAllOps);
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_SCSI_Depop_Command_Support_Individual(const tDevice * M_NONNULL device, tSCSI_Depop_Features* M_NONNULL depopFeatures)
{
    eReturnValues ret = SUCCESS;
    const uint8_t opcodeToCheck = 0x9E;
    const uint8_t serviceActionToCheckStart = 0x17;
    uint8_t loopLimit = 3;
    if (get_Device_Zoned_Type(device) == ZONED_TYPE_HOST_MANAGED || get_Device_Zoned_Type(device) == ZONED_TYPE_HOST_AWARE)
    {
        loopLimit = 4;
    }
    else
    {
        depopFeatures->removeElementAndModifyZonesSupported = SCSI_CMD_SUPPORT_NOT_SUPPORTED;
    }

    scsiOperationCodeInfoRequest request;
    for (uint8_t iter = 0; iter < loopLimit; ++iter)
    {
        M_INITIALIZE_STRUCTURE(&request, sizeof(scsiOperationCodeInfoRequest));
        request.operationCode = opcodeToCheck;
        request.serviceActionValid = true;
        request.serviceAction = serviceActionToCheckStart + iter;
        eSCSICmdSupport scsiCmdSupport = is_SCSI_Operation_Code_Supported(device, &request);
        switch(serviceActionToCheckStart + iter)
        {
            case 0x17:
                depopFeatures->valid = true;
                depopFeatures->getPhysicalElementStatusSupported = scsiCmdSupport;
                break;
            case 0x18:
                depopFeatures->valid = true;
                depopFeatures->removeElementAndTruncateSupported = scsiCmdSupport;
                break;
            case 0x19:
                depopFeatures->valid = true;
                depopFeatures->repopulateElementsSupported = scsiCmdSupport;
                break;
            case 0x1A:
                depopFeatures->valid = true;
                depopFeatures->removeElementAndModifyZonesSupported = scsiCmdSupport;
                break;
        }
        if (is_Invalid_Opcode(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
        {
            // No point asking again if we were told this operation code is invalid (request supported opcodes)
            break;
        }
        // TODO: Other conditions to exit early for.
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_SCSI_Depop_Features(const tDevice * M_NONNULL device, tSCSI_Depop_Features* M_NONNULL depopFeatures)
{
    eReturnValues ret = SUCCESS;
    if (depopFeatures == M_NULLPTR)
    {
        ret = BAD_PARAMETER;
    }
    else if (validate_SCSI_Depop_Features_Input(depopFeatures))
    {
        initialize_SCSI_Depop_Features_Output(depopFeatures);
        if (SUCCESS == get_SCSI_Depop_Time(device, &depopFeatures->depopulationTime))
        {
            depopFeatures->depopulationTime = depopFeatures->depopulationTime;
            depopFeatures->depopulationTimeValid = true;
            depopFeatures->valid = true;
        }
        ret = get_SCSI_Depop_Command_Support_All(device, depopFeatures);
        // TODO: Need to decide whether to keep making more requests or not.
        // Is the drive in a bad state where it cannot answer correctly?
        // Or was the failure for a different reason?
        if (SUCCESS != ret)
        {
            // Fallback: Try each op individually.
            ret = get_SCSI_Depop_Command_Support_Individual(device, depopFeatures);
        }
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
OPENSEA_OPERATIONS_API bool is_Depopulation_Feature_Supported(const tDevice* M_NONNULL device,
                                                              uint64_t* M_NULLABLE     depopulationTime)
{
    bool supported = false;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        tATA_Depop_Features depopFeatures;
        M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tATA_Depop_Features));
        depopFeatures.version = ATA_DEPOP_FEATURES_VERSION;
        depopFeatures.size = sizeof(tATA_Depop_Features);
        if (SUCCESS == get_ATA_Depop_Features(device, &depopFeatures))
        {
            if (depopFeatures.valid && depopFeatures.removeElementAndTruncateSupported == true)
            {
                supported = true;
                if (depopulationTime != M_NULLPTR)
                {
                    *depopulationTime = depopFeatures.depopulationTime;
                }
            }
        }
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        tSCSI_Depop_Features depopFeatures;
        M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tSCSI_Depop_Features));
        depopFeatures.version = SCSI_DEPOP_FEATURES_VERSION;
        depopFeatures.size = sizeof(tSCSI_Depop_Features);
        if (SUCCESS == get_SCSI_Depop_Features(device, &depopFeatures))
        {
            if (depopFeatures.valid)
            {
                if (depopFeatures.depopulationTimeValid && depopFeatures.depopulationTime > 0)
                {
                    supported = true;
                    if (depopulationTime != M_NULLPTR)
                    {
                        *depopulationTime = depopFeatures.depopulationTime;
                    }
                }
                if (depopFeatures.removeElementAndTruncateSupported == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
                {
                    supported = true;
                }
                else if (depopFeatures.removeElementAndTruncateSupported == SCSI_CMD_SUPPORT_NOT_SUPPORTED)
                {
                    supported = false;
                }
                if (supported && depopFeatures.depopulationTimeValid == false && depopulationTime != M_NULLPTR)
                {
                    *depopulationTime = UINT64_MAX;
                }
            }
        }
    }
    return supported;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
OPENSEA_OPERATIONS_API eReturnValues get_Number_Of_Descriptors(const tDevice* M_NONNULL device,
                                                               uint32_t* M_NONNULL      numberOfDescriptors)
{
    eReturnValues ret = NOT_SUPPORTED;

    if (numberOfDescriptors == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }

    DECLARE_ZERO_INIT_ARRAY(uint8_t, getPhysicalElementCount, LEGACY_DRIVE_SEC_SIZE);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        if (SUCCESS == ata_Get_Physical_Element_Status(device, 0, 0, 0, getPhysicalElementCount, LEGACY_DRIVE_SEC_SIZE))
        {
            *numberOfDescriptors = M_BytesTo4ByteValue(getPhysicalElementCount[3], getPhysicalElementCount[2],
                                                       getPhysicalElementCount[1], getPhysicalElementCount[0]);
            ret                  = SUCCESS;
        }
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        if (SUCCESS ==
            scsi_Get_Physical_Element_Status(device, 0, LEGACY_DRIVE_SEC_SIZE, 0, 0, getPhysicalElementCount))
        {
            *numberOfDescriptors = M_BytesTo4ByteValue(getPhysicalElementCount[0], getPhysicalElementCount[1],
                                                       getPhysicalElementCount[2], getPhysicalElementCount[3]);
            ret                  = SUCCESS;
        }
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(3)
M_PARAM_RW(4)
M_PARAM_RW(5)
M_PARAM_WO(6)
OPENSEA_OPERATIONS_API eReturnValues get_Physical_Element_Descriptors_2(const tDevice* M_NONNULL device,
                                                                        uint32_t             numberOfElementsExpected,
                                                                        uint32_t* M_NULLABLE depopElementID,
                                                                        uint16_t* M_NULLABLE maximumDepopulatedElements,
                                                                        uint16_t* M_NULLABLE currentDepopulatedElements,
                                                                        ptrPhysicalElement M_NONNULL elementList)
{
    // NOTE: Seagate legacy method uses head numbers starting at zero, but STD spec starts at 1. Add 1 to anything from
    // Seagate legacy method
    eReturnValues ret = NOT_SUPPORTED;

    if (elementList == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }

    // This should be a number of 512B blocks based on how many physical elements are supported by the drive.
    // NOTE: If this ever starts requesting a LOT of data, then this may need to be broken into multiple commands. - TJE
    uint32_t getPhysicalElementsDataSize =
        (numberOfElementsExpected * 32 /*bytes per descriptor*/) + 32 /*bytes for data header*/;
    // now round that to the nearest 512B sector
    getPhysicalElementsDataSize  = uint32_round_up_power2(getPhysicalElementsDataSize, LEGACY_DRIVE_SEC_SIZE);
    uint8_t* getPhysicalElements = C_CAST(uint8_t*, safe_calloc_aligned(getPhysicalElementsDataSize, sizeof(uint8_t),
                                                                        get_Device_IO_Minimum_Alignment(device)));
    if (getPhysicalElements != M_NULLPTR)
    {
        uint32_t numberOfDescriptorsReturned = UINT32_C(0);
        if (get_Device_DriveType(device) == ATA_DRIVE)
        {
            if (SUCCESS ==
                ata_Get_Physical_Element_Status(device, 0, 0, 0, getPhysicalElements, getPhysicalElementsDataSize))
            {
                ret = SUCCESS;
                // Fill in the struct here since ATA is little endian
                numberOfDescriptorsReturned = M_BytesTo4ByteValue(getPhysicalElements[7], getPhysicalElements[6],
                                                                  getPhysicalElements[5], getPhysicalElements[4]);

                if (depopElementID != M_NULLPTR)
                {
                    *depopElementID = M_BytesTo4ByteValue(getPhysicalElements[11], getPhysicalElements[10],
                                                          getPhysicalElements[9], getPhysicalElements[8]);
                }
                if (maximumDepopulatedElements != M_NULLPTR)
                {
                    *maximumDepopulatedElements = M_BytesTo2ByteValue(getPhysicalElements[13], getPhysicalElements[12]);
                }
                if (currentDepopulatedElements != M_NULLPTR)
                {
                    *currentDepopulatedElements = M_BytesTo2ByteValue(getPhysicalElements[15], getPhysicalElements[14]);
                }

                if (numberOfElementsExpected != numberOfDescriptorsReturned)
                {
                    if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
                    {
                        printf("WARNING: Drive returned %" PRIu32 " elements, but %" PRIu32 " were expected\n",
                               numberOfDescriptorsReturned, numberOfElementsExpected);
                    }
                }
            }
        }
        else if (get_Device_DriveType(device) == SCSI_DRIVE)
        {
            if (SUCCESS ==
                scsi_Get_Physical_Element_Status(device, 0, getPhysicalElementsDataSize, 0, 0, getPhysicalElements))
            {
                ret = SUCCESS;
                // Fill in the struct here since SCSI is big endian
                numberOfDescriptorsReturned = M_BytesTo4ByteValue(getPhysicalElements[4], getPhysicalElements[5],
                                                                  getPhysicalElements[6], getPhysicalElements[7]);

                if (depopElementID != M_NULLPTR)
                {
                    *depopElementID = M_BytesTo4ByteValue(getPhysicalElements[8], getPhysicalElements[9],
                                                          getPhysicalElements[10], getPhysicalElements[11]);
                }
                if (maximumDepopulatedElements != M_NULLPTR)
                {
                    *maximumDepopulatedElements = M_BytesTo2ByteValue(getPhysicalElements[12], getPhysicalElements[13]);
                }
                if (currentDepopulatedElements != M_NULLPTR)
                {
                    *currentDepopulatedElements = M_BytesTo2ByteValue(getPhysicalElements[14], getPhysicalElements[15]);
                }

                if (numberOfElementsExpected != numberOfDescriptorsReturned)
                {
                    printf("WARNING: Drive returned %" PRIu32 " elements, but %" PRIu32 " were expected\n",
                           numberOfDescriptorsReturned, numberOfElementsExpected);
                }
            }
        }
        if (ret == SUCCESS)
        {
            for (uint32_t elementIter = UINT32_C(0), offset = UINT32_C(32);
                 elementIter < numberOfDescriptorsReturned && offset < getPhysicalElementsDataSize;
                 ++elementIter, offset += UINT32_C(32))
            {
                // byte swap when we need it (ATA vs SCSI)
                elementList[elementIter].elementIdentifier =
                    M_BytesTo4ByteValue(getPhysicalElements[offset + 4], getPhysicalElements[offset + 5],
                                        getPhysicalElements[offset + 6], getPhysicalElements[offset + 7]);
                if (get_Device_DriveType(device) == ATA_DRIVE)
                {
                    byte_Swap_32(&elementList[elementIter].elementIdentifier);
                }
                elementList[elementIter].restorationAllowed = M_ToBool(getPhysicalElements[offset + 13] & BIT0);
                elementList[elementIter].elementType        = getPhysicalElements[offset + 14];
                elementList[elementIter].elementHealth      = getPhysicalElements[offset + 15];
                // byte swap when we need it (ATA vs SCSI)
                elementList[elementIter].associatedCapacity =
                    M_BytesTo8ByteValue(getPhysicalElements[offset + 16], getPhysicalElements[offset + 17],
                                        getPhysicalElements[offset + 18], getPhysicalElements[offset + 19],
                                        getPhysicalElements[offset + 20], getPhysicalElements[offset + 21],
                                        getPhysicalElements[offset + 22], getPhysicalElements[offset + 23]);
                if (get_Device_DriveType(device) == ATA_DRIVE)
                {
                    byte_Swap_64(&elementList[elementIter].associatedCapacity);
                }
            }
        }
        safe_free_aligned(&getPhysicalElements);
    }
    else
    {
        ret = MEMORY_FAILURE;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_Physical_Element_Descriptors(const tDevice* M_NONNULL device,
                                                                      uint32_t                 numberOfElementsExpected,
                                                                      ptrPhysicalElement M_NONNULL elementList)
{
    uint32_t depopElementID = UINT32_C(0);
    uint16_t maxDepop       = UINT16_C(0);
    uint16_t currentDepop   = UINT16_C(0);
    return get_Physical_Element_Descriptors_2(device, numberOfElementsExpected, &depopElementID, &maxDepop,
                                              &currentDepop, elementList);
}

M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_Physical_Element_Descriptors_2(uint32_t                     numberOfElements,
                                                                ptrPhysicalElement M_NONNULL elementList,
                                                                uint64_t                     depopulateTime,
                                                                uint32_t                     depopElementID,
                                                                uint16_t                     maximumDepopulatedElements,
                                                                uint16_t                     currentDepopulatedElements)
{
    // print out the list of descriptors
    print_str("\nElement Types:\n");
    print_str("\t P - physical element\n");
    print_str("\t S - storage element\n");

    print_str("\nApproximate time to depopulate: ");
    if (depopulateTime == UINT64_MAX || depopulateTime == 0)
    {
        print_str("Not reported\n");
    }
    else
    {
        uint16_t days    = UINT16_C(0);
        uint8_t  hours   = UINT8_C(0);
        uint8_t  minutes = UINT8_C(0);
        uint8_t  seconds = UINT8_C(0);
        convert_Seconds_To_Displayable_Time(depopulateTime, M_NULLPTR, &days, &hours, &minutes, &seconds);
        print_Time_To_Screen(M_NULLPTR, &days, &hours, &minutes, &seconds);
        print_str("\n");
        if (is_Possible_Invalid_Depop_Time_Value(depopulateTime))
        {
            print_str("NOTE: This time value may not be an accurate estimate of true completion\n");
            print_str("      time. The reported time is commonly seen as a placeholder/maximum\n");
            print_str("      value rather than an exact estimate.\n");
        }
    }
    if (depopElementID > 0)
    {
        printf("Current Element being depopulated: %" PRIu32 "\n", depopElementID);
    }
    if (maximumDepopulatedElements > 0)
    {
        printf("Maximum Depopulated Elements: %" PRIu16 "\n", maximumDepopulatedElements);
    }
    if (currentDepopulatedElements > 0)
    {
        printf("Current Depopulated Elements: %" PRIu16 "\n", currentDepopulatedElements);
    }
    print_str("\nElement #\tType\tHealth\tStatus\t\tAssociated MaxLBA\tRebuild Allowed\n");
    print_str("----------------------------------------------------------------------------------\n");
    for (uint32_t elementIter = UINT32_C(0); elementIter < numberOfElements; ++elementIter)
    {
#define PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH 23
        DECLARE_ZERO_INIT_ARRAY(char, statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH);
#define PHYSICAL_ELEMENT_CAPACITY_STRING_MAX_LENGTH 21
        DECLARE_ZERO_INIT_ARRAY(char, capacityString, PHYSICAL_ELEMENT_CAPACITY_STRING_MAX_LENGTH);
        char elementType = 'P'; // physical element
#define PHYSICAL_ELEMENT_REBUILD_ALLOWED_STRING_MAX_LENGTH 4
        DECLARE_ZERO_INIT_ARRAY(char, rebuildAllowed, PHYSICAL_ELEMENT_REBUILD_ALLOWED_STRING_MAX_LENGTH);
        if (elementList[elementIter].elementHealth == 0x0)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Not reported"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Not reported\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else if (elementList[elementIter].elementHealth >= 0x1 && elementList[elementIter].elementHealth <= 0x63)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "In Limit"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"In Limit\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0x64)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "At Limit"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"At Limit\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else if (elementList[elementIter].elementHealth >= 0x65 && elementList[elementIter].elementHealth <= 0xCF)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Over Limit"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Over Limit\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0xFB)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Repopulate Error"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Repopulate Error\" to statusString for %s (Likely truncation)\n", __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0xFC)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Repopulate in progress"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Repopulate in progress\" to statusString for %s (Likely truncation)\n",
                        __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0xFD)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Depopulate Error"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Depopulate Error\" to statusString for %s (Likely truncation)\n", __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0xFE)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Depopulate in progress"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Depopulate in progress\" to statusString for %s (Likely truncation)\n",
                        __func__);
                }
        }
        else if (elementList[elementIter].elementHealth == 0xFF)
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Depopulated"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Depopulated\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else
        {
            if (0 != safe_strcpy(statusString, PHYSICAL_ELEMENT_STATUS_STRING_MAX_LENGTH, "Reserved"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Reserved\" to statusString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        if (elementList[elementIter].associatedCapacity == UINT64_MAX)
        {
            // Drive doesn't report this
            if (0 != safe_strcpy(capacityString, PHYSICAL_ELEMENT_CAPACITY_STRING_MAX_LENGTH, "N/A"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"N/A\" to capacityString for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else
        {
            if (0 > snprintf_err_handle(capacityString, PHYSICAL_ELEMENT_CAPACITY_STRING_MAX_LENGTH, "%" PRIu64,
                                        elementList[elementIter].associatedCapacity))
            {
                perror("Error formatting capacity string (likely truncation)");
            }
        }
        if (elementList[elementIter].elementType == 1)
        {
            elementType = 'S';
        }
        if (elementList[elementIter].restorationAllowed)
        {
            if (0 != safe_strcpy(rebuildAllowed, PHYSICAL_ELEMENT_REBUILD_ALLOWED_STRING_MAX_LENGTH, "Yes"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Yes\" to rebuildAllowed for %s (Likely truncation)\n",
                                       __func__);
                }
        }
        else
        {
            if (0 != safe_strcpy(rebuildAllowed, PHYSICAL_ELEMENT_REBUILD_ALLOWED_STRING_MAX_LENGTH, "No"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"No\" to rebuildAllowed for %s (Likely truncation)\n", __func__);
                }
        }
        printf("%9" PRIu32 "\t%c  \t%3" PRIu8 " \t%-23s\t%-17s\t%s\n", elementList[elementIter].elementIdentifier,
               elementType, elementList[elementIter].elementHealth, statusString, capacityString, rebuildAllowed);
    }
    print_str("\nNOTE: At least one element must be able to be rebuilt to repopulate and rebuild.\n");
}

M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_Physical_Element_Descriptors(uint32_t                     numberOfElements,
                                                              ptrPhysicalElement M_NONNULL elementList,
                                                              uint64_t                     depopulateTime)
{
    show_Physical_Element_Descriptors_2(numberOfElements, elementList, depopulateTime, 0, 0, 0);
}

// NOTE: This definition belongs in opensea-transport cmds.h/.c
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues depopulate_Physical_Element(const tDevice* M_NONNULL device,
                                                                 uint32_t                 elementDescriptorID,
                                                                 uint64_t                 requestedMaxLBA)
{
    eReturnValues ret = NOT_SUPPORTED;
    os_Get_Exclusive(M_CONST_CAST(tDevice*, device));
    os_Lock_Device(device);
    os_Unmount_File_Systems_On_Device(device);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        ret = ata_Remove_Element_And_Truncate(device, elementDescriptorID, requestedMaxLBA);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = scsi_Remove_And_Truncate(device, requestedMaxLBA, elementDescriptorID);
    }
    os_Unlock_Device(device);
    return ret;
}

static M_INLINE bool is_Depop_In_Progress(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_NOT_READY && asc == 0x04 && ascq == 0x24);
}

static M_INLINE bool is_Repop_In_Progress(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_NOT_READY && asc == 0x04 && ascq == 0x25);
}

static M_INLINE bool is_Depop_Microcode_Activation_Required(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_NOT_READY && asc == 0x04 && ascq == 0x1E);
}

static M_INLINE bool is_Depop_Invalid_Field_In_CDB(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_ILLEGAL_REQUEST && asc == 0x24 && ascq == 0x00);
}

static M_INLINE bool is_Depop_Failed(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_MEDIUM_ERROR && asc == 0x31 && ascq == 0x04);
}

static M_INLINE bool is_Repop_Failed(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    return M_ToBool(senseKey == SENSE_KEY_MEDIUM_ERROR && asc == 0x31 && ascq == 0x05);
}

M_PARAM_RO(1)
M_PARAM_WO(2)
M_PARAM_WO(3)
static eReturnValues ata_get_Depopulate_Progress(const tDevice* M_NONNULL device,
                                                 eDepopStatus* M_NONNULL  depopStatus,
                                                 double* M_NONNULL        progress)
{
    eReturnValues ret                       = NOT_SUPPORTED;
    bool          workaroundIncompleteSense = false;
    uint8_t       senseKey                  = UINT8_C(0);
    uint8_t       asc                       = UINT8_C(0);
    uint8_t       ascq                      = UINT8_C(0);
    if (SUCCESS == ata_Request_Sense_Data(device, &senseKey, &asc, &ascq))
    {
        ret = SUCCESS;
        if (is_Depop_In_Progress(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_IN_PROGRESS;
        }
        else if (is_Repop_In_Progress(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_REPOP_IN_PROGRESS;
        }
        else if (is_Depop_Microcode_Activation_Required(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_MICROCODE_NEEDS_ACTIVATION;
        }
        else if (is_Depop_Invalid_Field_In_CDB(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_INVALID_FIELD;
        }
        else if (is_Depop_Failed(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_FAILED;
        }
        else if (is_Repop_Failed(senseKey, asc, ascq))
        {
            *depopStatus = DEPOP_REPOP_FAILED;
        }
        else
        {
            workaroundIncompleteSense = true;
            ret                       = NOT_SUPPORTED;
        }
    }
    else
    {
        workaroundIncompleteSense = true;
        ret                       = NOT_SUPPORTED;
    }
    if (workaroundIncompleteSense)
    {
        // Send the get physical element status command and check if any say depopulation/repopulation in progress
        // or had an error. read physical element status to see if any of the specified element number matches any
        // that were found
        uint32_t      numberOfDescriptors = UINT32_C(0);
        eReturnValues getDescirptors      = get_Number_Of_Descriptors(device, &numberOfDescriptors);
        if (SUCCESS == getDescirptors && numberOfDescriptors > 0)
        {
            ptrPhysicalElement elementList =
                M_REINTERPRET_CAST(ptrPhysicalElement, safe_calloc(numberOfDescriptors, sizeof(physicalElement)));
            if (elementList != M_NULLPTR)
            {
                if (SUCCESS == get_Physical_Element_Descriptors(device, numberOfDescriptors, elementList))
                {
                    // loop through and check associatedCapacity and elementIdentifiers
                    bool foundStatus = false;
                    ret              = SUCCESS;
                    for (uint32_t elementID = UINT32_C(0); !foundStatus && elementID < numberOfDescriptors; ++elementID)
                    {
                        switch (elementList[elementID].elementHealth)
                        {
                        case 0xFB: // repop error
                            *depopStatus = DEPOP_REPOP_FAILED;
                            foundStatus  = true;
                            break;
                        case 0xFC: // repop in progress
                            *depopStatus = DEPOP_REPOP_IN_PROGRESS;
                            foundStatus  = true;
                            break;
                        case 0xFD: // depop error
                            *depopStatus = DEPOP_FAILED;
                            foundStatus  = true;
                            break;
                        case 0xFE: // depop in progress
                            *depopStatus = DEPOP_IN_PROGRESS;
                            foundStatus  = true;
                            break;
                        case 0xFF: // depop completed successfully
                        default:
                            break;
                        }
                    }
                }
                else
                {
                    ret = NOT_SUPPORTED;
                }
                safe_free_physical_element(&elementList);
            }
        }
        else
        {
            ret = getDescirptors;
        }
    }

    if (progress != M_NULLPTR)
    {
        if (*depopStatus == DEPOP_REPOP_IN_PROGRESS || *depopStatus == DEPOP_IN_PROGRESS)
        {
            *progress = 255.0;
        }
        else
        {
            *progress = 0.0;
        }
    }

    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
M_PARAM_WO(3)
static eReturnValues scsi_get_Depopulate_Progress(const tDevice* M_NONNULL device,
                                                  eDepopStatus* M_NONNULL  depopStatus,
                                                  double* M_NONNULL        progress)
{
    eReturnValues ret = NOT_SUPPORTED;
    DECLARE_ZERO_INIT_ARRAY(uint8_t, senseData, SPC3_SENSE_LEN);
    senseDataFields senseFields;
    M_INITIALIZE_STRUCTURE(&senseFields, sizeof(senseDataFields));
    if (SUCCESS == scsi_Request_Sense_Cmd(device, true, senseData, SPC3_SENSE_LEN))
    {
        ret = SUCCESS;
        get_Sense_Data_Fields(senseData, SPC3_SENSE_LEN, &senseFields);
        // now that we've read all the fields, check for known sense data and fill in progress if any.
        if (is_Depop_In_Progress(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_IN_PROGRESS;
        }
        else if (is_Repop_In_Progress(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_REPOP_IN_PROGRESS;
        }
        else if (is_Depop_Microcode_Activation_Required(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_MICROCODE_NEEDS_ACTIVATION;
        }
        else if (is_Depop_Invalid_Field_In_CDB(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_INVALID_FIELD;
        }
        else if (is_Depop_Failed(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_FAILED;
        }
        else if (is_Repop_Failed(senseFields.scsiStatusCodes.senseKey, senseFields.scsiStatusCodes.asc, senseFields.scsiStatusCodes.ascq))
        {
            *depopStatus = DEPOP_REPOP_FAILED;
        }
        else if (senseFields.scsiStatusCodes.senseKey == 0 && senseFields.scsiStatusCodes.asc == 0 &&
                 senseFields.scsiStatusCodes.ascq == 0)
        {
            *depopStatus = DEPOP_NOT_IN_PROGRESS;
        }
        else
        {
            ret = UNKNOWN;
        }
    }
    else
    {
        // If this failed, there is likely a bigger problem! But we can try getting physical element status
        ret = FAILURE;
    }

    if (progress != M_NULLPTR)
    {
        if (*depopStatus == DEPOP_REPOP_IN_PROGRESS || *depopStatus == DEPOP_IN_PROGRESS)
        {
            if (progress != M_NULLPTR && senseFields.senseKeySpecificInformation.senseKeySpecificValid &&
                senseFields.senseKeySpecificInformation.type == SENSE_KEY_SPECIFIC_PROGRESS_INDICATION)
            {
                *progress = get_SCSI_Progress_Indicator_PercentD(
                    senseFields.senseKeySpecificInformation.progress.progressIndication);
            }
            else if (progress != M_NULLPTR)
            {
                *progress = 255.0;
            }
        }
        else
        {
            *progress = 0.0;
        }
    }

    return ret;
}

// NOTE: This may NOT give percentage. This will happen on ATA drives, but you can check that it is still running or
// not. - TJE On ATA drives, if in progress, the progress variable will get set to 255 since it is not possible to
// determine actual progress
M_PARAM_RO(1)
M_PARAM_WO(2)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_Depopulate_Progress(const tDevice* M_NONNULL device,
                                                             eDepopStatus* M_NONNULL  depopStatus,
                                                             double* M_NONNULL        progress)
{
    eReturnValues ret = NOT_SUPPORTED;

    if (depopStatus == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }

    *depopStatus = DEPOP_NOT_IN_PROGRESS;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        ret = ata_get_Depopulate_Progress(device, depopStatus, progress);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = scsi_get_Depopulate_Progress(device, depopStatus, progress);
    }
    return ret;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API eReturnValues show_Depop_Repop_Progress(const tDevice* M_NONNULL device)
{
    eReturnValues ret         = NOT_SUPPORTED;
    eDepopStatus  depopStatus = DEPOP_NOT_IN_PROGRESS;
    double        progress    = 0.0;
    if (SUCCESS == get_Depopulate_Progress(device, &depopStatus, &progress))
    {
        ret = SUCCESS;
        switch (depopStatus)
        {
        case DEPOP_NOT_IN_PROGRESS:
            print_str("Depopulation/repopulation is not in progress.\n");
            break;
        case DEPOP_IN_PROGRESS:
            print_str("Depopulation in progress: ");
            if (progress > 100)
            {
                print_str("Progress indication not available.\n");
            }
            else
            {
                printf("%0.02f%%\n", progress);
            }
            ret = IN_PROGRESS;
            break;
        case DEPOP_REPOP_IN_PROGRESS:
            print_str("Repopulation in progress: ");
            if (progress > 100)
            {
                print_str("Progress indication not available.\n");
            }
            else
            {
                printf("%0.02f%%\n", progress);
            }
            ret = IN_PROGRESS;
            break;
        case DEPOP_FAILED:
            print_str("Depopulation failed.\n");
            break;
        case DEPOP_REPOP_FAILED:
            print_str("Repopulation failed.\n");
            break;
        case DEPOP_MICROCODE_NEEDS_ACTIVATION:
            print_str("Depopulation/repopulation requires microcode activation before it can be run.\n");
            break;
        default:
            print_str(
                "Unknown depopulation/repopulation status. The feature may not be supported, or is not running.\n");
            break;
        }
    }
    else
    {
        ret = FAILURE;
        print_str("A failure was encountered when checking for progress on depopulation/repopulation.\n");
    }
    return ret;
}

#define DEPOP_OPERATION_STRING "Depopulation"
#define REPOP_OPERATION_STRING "Repopulation"

M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
static M_INLINE void print_Depop_Start(uint64_t depopTime, const char* M_NONNULL operation)
{
    printf("Starting %s.\n", operation);
    if (depopTime == UINT64_MAX || depopTime == 0)
    {
        print_str("Not reported\n");
    }
    else
    {
        uint16_t days    = UINT16_C(0);
        uint8_t  hours   = UINT8_C(0);
        uint8_t  minutes = UINT8_C(0);
        uint8_t  seconds = UINT8_C(0);
        convert_Seconds_To_Displayable_Time(depopTime, M_NULLPTR, &days, &hours, &minutes, &seconds);
        printf("Starting %s. Approximate time until completion: ", operation);
        print_Time_To_Screen(M_NULLPTR, &days, &hours, &minutes, &seconds);
        print_str("\n");
        if (is_Possible_Invalid_Depop_Time_Value(depopTime))
        {
            print_str("NOTE: This time value may not be an accurate estimate of true completion\n");
            print_str("      time. The reported time is commonly seen as a placeholder/maximum\n");
            print_str("      value rather than an exact estimate.\n");
        }
    }
    print_str("Do not remove power or attempt other access as interrupting it may make\n");
    print_str("the drive unusable or require performing this command again!!\n");
}

M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
static eReturnValues determine_Depop_Failure_Reason(const tDevice* M_NONNULL device,
                                                    eReturnValues            ret,
                                                    const char* M_NONNULL    operation,
                                                    uint32_t                 elementDescriptorID,
                                                    uint64_t                 requestedMaxLBA)
{
    bool invalidElement             = false;
    bool invalidMaxLBA              = false;
    bool repopulatableElementsError = false;

    ret = FAILURE;
    // read physical element status to see if any of the specified element number matches any that were
    // found
    uint32_t repopulatableElements        = UINT32_C(0);
    uint32_t currentlyDepopulatedElements = UINT32_C(0);
    uint32_t numberOfDescriptors          = UINT32_C(0);
    get_Number_Of_Descriptors(device, &numberOfDescriptors);
    if (numberOfDescriptors > 0)
    {
        ptrPhysicalElement elementList =
            M_REINTERPRET_CAST(ptrPhysicalElement, safe_calloc(numberOfDescriptors, sizeof(physicalElement)));
        if (elementList != M_NULLPTR)
        {
            if (SUCCESS == get_Physical_Element_Descriptors(device, numberOfDescriptors, elementList))
            {
                // loop through and check associatedCapacity and elementIdentifiers
                bool foundDescriptor = false;
                for (uint32_t elementID = UINT32_C(0); elementID < numberOfDescriptors; ++elementID)
                {
                    if (elementList[elementID].elementIdentifier == elementDescriptorID)
                    {
                        // found the descriptor, so it's not a issue of not finding it
                        foundDescriptor = true;
                        // check associated maxLBA
                        if (elementList[elementID].associatedCapacity != UINT64_MAX && requestedMaxLBA != 0 &&
                            requestedMaxLBA > elementList[elementID].associatedCapacity)
                        {
                            // tried requesting a new capacity greater than what the device can support...so
                            // this will trigger an error
                            invalidMaxLBA = true;
                        }
                    }
                    if (elementList[elementID].elementHealth == 0xFF) // depopulated successfully
                    {
                        ++currentlyDepopulatedElements;
                        if (elementList[elementID].restorationAllowed)
                        {
                            ++repopulatableElements;
                        }
                    }
                }
                if (!foundDescriptor)
                {
                    invalidElement = true;
                }
            }
            safe_free_physical_element(&elementList);
        }
    }
    if (currentlyDepopulatedElements > 0)
    {
        if (repopulatableElements > 0)
        {
            repopulatableElementsError = true;
        }
    }
    if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
    {
        if (strcmp(operation, REPOP_OPERATION_STRING) == 0)
        {
            if (repopulatableElementsError)
            {
                print_str("Unknown error when trying to repopulate elements.\n");
            }
            else
            {
                if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
                {
                    print_str("Repopulation of elements is not supported as currently depopulated "
                              "elements do not support being repopulated.\n");
                }
            }
        }
        if (invalidElement)
        {
            printf("%s failed due to invalid element specified\n", operation);
        }
        else if (invalidMaxLBA)
        {
            printf("%s failed due to invalid new max LBA specified\n", operation);
        }
        else
        {
            printf("%s failed with invalid field. Invalid element specified, or invalid new max "
                   "LBA or some other error\n",
                   operation);
        }
    }
    return ret;
}

M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
static eReturnValues check_Depop_Command_Result_SCSI(const tDevice* M_NONNULL device,
                                                     eReturnValues            ret,
                                                     const char* M_NONNULL    operation,
                                                     uint32_t                 elementDescriptorID,
                                                     uint64_t                 requestedMaxLBA)
{
    // On SAS, we'll have sense data, on ATA we can attempt to request sense, but some systems/controllers
    // do this for us and make this impossible to retrieve...so we need to work around this
    if (is_Microcode_Activation_Required(device->drive_info.lastCommandSenseData,
                                         SPC3_SENSE_LEN)) // microcode activation required
    {
        if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
        {
            printf("%s cannot be started. Microcode must be activated first.\n", operation);
        }
        ret = FAILURE;
    }
    else if (is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
    {
        ret = FAILURE;
        ret = determine_Depop_Failure_Reason(device, ret, operation, elementDescriptorID, requestedMaxLBA);
    }
    else if (is_Command_Sequence_Error(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
    {
        // command sequence error means all depopulated elements do not allow restoration
        // (at least one needs to support this)
        {
            ret = FAILURE;
        }
    }
    return ret;
}

M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
static eReturnValues check_Depop_Command_Result_ATA(const tDevice* M_NONNULL device,
                                                    eReturnValues            ret,
                                                    const char* M_NONNULL    operation,
                                                    uint32_t                 elementDescriptorID,
                                                    uint64_t                 requestedMaxLBA)
{
    bool    workaroundIncompleteSense = false;
    uint8_t senseKey                  = UINT8_C(0);
    uint8_t asc                       = UINT8_C(0);
    uint8_t ascq                      = UINT8_C(0);
    if (SUCCESS == ata_Request_Sense_Data(device, &senseKey, &asc, &ascq))
    {
        if (is_Depop_Microcode_Activation_Required(senseKey, asc, ascq))
        {
            if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
            {
                print_str("Depopulation cannot be started. Microcode must be activated first.\n");
            }
            ret = FAILURE;
        }
        else if (is_Depop_Invalid_Field_In_CDB(senseKey, asc, ascq))
        {
            ret = FAILURE;
            ret = determine_Depop_Failure_Reason(device, ret, operation, elementDescriptorID, requestedMaxLBA);
        }
        else if (senseKey == SENSE_KEY_ILLEGAL_REQUEST && asc == 0x2C && ascq == 0x00) // command sequence error
        {
            ret = FAILURE;
        }
        else
        {
            workaroundIncompleteSense = true;
        }
    }
    else
    {
        workaroundIncompleteSense = true;
    }
    if (workaroundIncompleteSense)
    {
        bool reasonFound = false;
        // This means that something about the command was not liked...first check if microcode needs
        // activation
        DECLARE_ZERO_INIT_ARRAY(uint8_t, currentSettings, LEGACY_DRIVE_SEC_SIZE);
        if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_IDENTIFY_DEVICE_DATA, ATA_ID_DATA_LOG_CURRENT_SETTINGS,
                                                 currentSettings, LEGACY_DRIVE_SEC_SIZE, 0))
        {
            uint64_t currentSettingsHeader =
                M_BytesTo8ByteValue(currentSettings[7], currentSettings[6], currentSettings[5], currentSettings[4],
                                    currentSettings[3], currentSettings[2], currentSettings[1], currentSettings[0]);
            if (currentSettingsHeader & BIT63 && M_Byte2(currentSettingsHeader) == ATA_ID_DATA_LOG_CURRENT_SETTINGS &&
                M_Word0(currentSettingsHeader) >= 0x0001)
            {
                // valid data
                uint64_t currentSettingsQWord = M_BytesTo8ByteValue(
                    currentSettings[15], currentSettings[14], currentSettings[13], currentSettings[12],
                    currentSettings[11], currentSettings[10], currentSettings[9], currentSettings[8]);
                if (currentSettingsQWord & BIT63 && currentSettingsQWord & BIT19)
                {
                    if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
                    {
                        printf("%s cannot be started. Microcode must be activated first.\n", operation);
                    }
                    ret         = FAILURE;
                    reasonFound = true;
                }
            }
        }
        if (!reasonFound)
        {
            ret = determine_Depop_Failure_Reason(device, ret, operation, elementDescriptorID, requestedMaxLBA);
        }
    }
    return ret;
}

M_NULL_TERM_STRING(2)
M_PARAM_RO(2) static eReturnValues poll_Depop_Progress(const tDevice* M_NONNULL device, const char* M_NONNULL operation)
{
    eReturnValues ret = SUCCESS;
    // SCSI and ATA will be handled differently.
    // SCSI can report progress percentage in sense data. ATA does not do this.
    // Furthermore, request sense data from ATA may or may not work or get the information we want
    eDepopStatus  depopStatus   = DEPOP_NOT_IN_PROGRESS; // start with this until we start polling
    double        progress      = 0.0;
    uint16_t      delayTime     = UINT16_C(15);
    eReturnValues progressCheck = SUCCESS;
    if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
    {
        print_str("\n");
    }
    // keep the USB bus from entering idle power mode during the progress waits; failures are
    // not fatal. same pattern as poll_DST_Progress
    os_Disable_Idle_Power(device);
    do
    {
        delay_Seconds(delayTime);
        progressCheck = get_Depopulate_Progress(device, &depopStatus, &progress);
        if (progressCheck == SUCCESS && (depopStatus == DEPOP_IN_PROGRESS || depopStatus == DEPOP_REPOP_IN_PROGRESS))
        {
            if (progress > 100.0)
            {
                if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
                {
                    printf("\r%s is in progress, but progress indication is not available.", operation);
                }
            }
            else
            {
                if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
                {
                    printf("\r%s progress: %0.02f%%", operation, progress);
                }
            }
        }
    } while ((depopStatus == DEPOP_IN_PROGRESS || depopStatus == DEPOP_REPOP_IN_PROGRESS) && progressCheck == SUCCESS);
    os_Restore_Idle_Power(device);
    if (progressCheck == SUCCESS)
    {
        switch (depopStatus)
        {
        case DEPOP_NOT_IN_PROGRESS:
            ret = SUCCESS;
            break;
        case DEPOP_FAILED:
        case DEPOP_REPOP_FAILED:
            ret = FAILURE;
            break;
        case DEPOP_INVALID_FIELD:
        case DEPOP_MICROCODE_NEEDS_ACTIVATION:
            ret = UNKNOWN;
            break;
        case DEPOP_IN_PROGRESS:
        case DEPOP_REPOP_IN_PROGRESS:
            // should not happen but handling it here just in case and to keep the enum complete
            ret = IN_PROGRESS;
            break;
        }
    }
    else
    {
        ret = UNKNOWN;
    }
    return ret;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues perform_Depopulate_Physical_Element(const tDevice* M_NONNULL device,
                                                                         uint32_t                 elementDescriptorID,
                                                                         uint64_t                 requestedMaxLBA,
                                                                         bool                     pollForProgress)
{
    return perform_Depopulate_Physical_Element2(device, elementDescriptorID, requestedMaxLBA, pollForProgress, false);
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues perform_Depopulate_Physical_Element2(const tDevice* M_NONNULL device,
                                                                          uint32_t                 elementDescriptorID,
                                                                          uint64_t                 requestedMaxLBA,
                                                                          bool                     pollForProgress,
                                                                          bool                     modifyZones)
{
    eReturnValues ret       = NOT_SUPPORTED;
    uint64_t      depopTime = UINT64_C(0);
    if (is_Depopulation_Feature_Supported(device, &depopTime))
    {
        if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
        {
            print_Depop_Start(depopTime, DEPOP_OPERATION_STRING);
        }
        if (modifyZones)
        {
            ret = depopulate_Physical_Element_And_Modify_Zones(device, elementDescriptorID);
        }
        else
        {
            ret = depopulate_Physical_Element(device, elementDescriptorID, requestedMaxLBA);
        }
        if (ret != SUCCESS)
        {
            if (get_Device_DriveType(device) == SCSI_DRIVE)
            {
                ret = check_Depop_Command_Result_SCSI(device, ret, DEPOP_OPERATION_STRING, elementDescriptorID,
                                                      requestedMaxLBA);
            }
            else if (get_Device_DriveType(device) == ATA_DRIVE)
            {
                ret = check_Depop_Command_Result_ATA(device, ret, DEPOP_OPERATION_STRING, elementDescriptorID,
                                                     requestedMaxLBA);
            }
        }
        else
        {
            if (pollForProgress)
            {
                ret = poll_Depop_Progress(device, DEPOP_OPERATION_STRING);
            }
        }
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static bool is_Depopulate_And_Modify_Zones_Supported_ATA(const tDevice* M_NONNULL device,
                                                         uint64_t* M_NULLABLE     depopulationTime)
{
    bool supported = false;
    tATA_Depop_Features depopFeatures;
    M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tATA_Depop_Features));
    depopFeatures.version = ATA_DEPOP_FEATURES_VERSION;
    depopFeatures.size = sizeof(tATA_Depop_Features);
    if (SUCCESS == get_ATA_Depop_Features(device, &depopFeatures))
    {
        if (depopFeatures.valid && depopFeatures.removeElementAndModifyZonesSupported == true)
        {
            supported = true;
            if (depopulationTime != M_NULLPTR)
            {
                *depopulationTime = depopFeatures.depopulationTime;
            }
        }
    }
    return supported;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static bool is_Depopulate_And_Modify_Zones_Supported_SCSI(const tDevice* M_NONNULL device,
                                                          uint64_t* M_NULLABLE     depopulationTime)
{
    bool supported = false;
    tSCSI_Depop_Features depopFeatures;
    M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tSCSI_Depop_Features));
    depopFeatures.version = SCSI_DEPOP_FEATURES_VERSION;
    depopFeatures.size = sizeof(tSCSI_Depop_Features);
    if (SUCCESS == get_SCSI_Depop_Features(device, &depopFeatures))
    {
        if (depopFeatures.valid)
        {
            if (depopFeatures.depopulationTimeValid && depopFeatures.depopulationTime > 0)
            {
                supported = true;
                if (depopulationTime != M_NULLPTR)
                {
                    *depopulationTime = depopFeatures.depopulationTime;
                }
            }
            if (depopFeatures.removeElementAndModifyZonesSupported == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supported = true;
            }
            else if (depopFeatures.removeElementAndModifyZonesSupported == SCSI_CMD_SUPPORT_NOT_SUPPORTED)
            {
                supported = false;
            }
            if (supported && depopFeatures.depopulationTimeValid == false && depopulationTime != M_NULLPTR)
            {
                *depopulationTime = UINT64_MAX;
            }
        }
    }
    return supported;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
OPENSEA_OPERATIONS_API bool is_Depopulate_And_Modify_Zones_Supported(const tDevice* M_NONNULL device,
                                                                     uint64_t* M_NULLABLE     depopulationTime)
{
    bool supported = false;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        supported = is_Depopulate_And_Modify_Zones_Supported_ATA(device, depopulationTime);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        supported = is_Depopulate_And_Modify_Zones_Supported_SCSI(device, depopulationTime);
    }
    return supported;
}

// NOTE: This definition belongs in opensea-transport cmds.h/.c
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues depopulate_Physical_Element_And_Modify_Zones(const tDevice* M_NONNULL device,
                                                                                  uint32_t elementDescriptorID)
{
    eReturnValues ret = NOT_SUPPORTED;
    os_Get_Exclusive(M_CONST_CAST(tDevice*, device));
    os_Lock_Device(device);
    os_Unmount_File_Systems_On_Device(device);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        ret = ata_Remove_Element_And_Modify_Zones(device, elementDescriptorID);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = scsi_Remove_Element_And_Modify_Zones(device, elementDescriptorID);
    }
    os_Unlock_Device(device);
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static bool is_Repopulate_Feature_Supported_ATA(const tDevice* M_NONNULL device, uint64_t* M_NULLABLE depopulationTime)
{
    bool supported = false;
    tATA_Depop_Features depopFeatures;
    M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tATA_Depop_Features));
    depopFeatures.version = ATA_DEPOP_FEATURES_VERSION;
    depopFeatures.size = sizeof(tATA_Depop_Features);
    if (SUCCESS == get_ATA_Depop_Features(device, &depopFeatures))
    {
        if (depopFeatures.valid && depopFeatures.repopulateElementsSupported == true)
        {
            supported = true;
            if (depopulationTime != M_NULLPTR)
            {
                *depopulationTime = depopFeatures.depopulationTime;
            }
        }
    }
    return supported;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static bool is_Repopulate_Feature_Supported_SCSI(const tDevice* M_NONNULL device, uint64_t* M_NULLABLE depopulationTime)
{
    bool supported = false;
    tSCSI_Depop_Features depopFeatures;
    M_INITIALIZE_STRUCTURE(&depopFeatures, sizeof(tSCSI_Depop_Features));
    depopFeatures.version = SCSI_DEPOP_FEATURES_VERSION;
    depopFeatures.size = sizeof(tSCSI_Depop_Features);
    if (SUCCESS == get_SCSI_Depop_Features(device, &depopFeatures))
    {
        if (depopFeatures.valid)
        {
            if (depopFeatures.depopulationTimeValid && depopFeatures.depopulationTime > 0)
            {
                supported = true;
                if (depopulationTime != M_NULLPTR)
                {
                    *depopulationTime = depopFeatures.depopulationTime;
                }
            }
            if (depopFeatures.repopulateElementsSupported == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supported = true;
            }
            else if (depopFeatures.repopulateElementsSupported == SCSI_CMD_SUPPORT_NOT_SUPPORTED)
            {
                supported = false;
            }
            if (supported && depopFeatures.depopulationTimeValid == false && depopulationTime != M_NULLPTR)
            {
                *depopulationTime = UINT64_MAX;
            }
        }
    }
    return supported;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
OPENSEA_OPERATIONS_API bool is_Repopulate_Feature_Supported(const tDevice* M_NONNULL device,
                                                            uint64_t* M_NULLABLE     depopulationTime)
{
    bool supported = false;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        supported = is_Repopulate_Feature_Supported_ATA(device, depopulationTime);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        supported = is_Repopulate_Feature_Supported_SCSI(device, depopulationTime);
    }
    return supported;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API eReturnValues repopulate_Elements(const tDevice* M_NONNULL device)
{
    eReturnValues ret = NOT_SUPPORTED;
    os_Get_Exclusive(M_CONST_CAST(tDevice*, device));
    os_Lock_Device(device);
    os_Unmount_File_Systems_On_Device(device);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        ret = ata_Restore_Elements_And_Rebuild(device);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = scsi_Restore_Elements_And_Rebuild(device);
    }
    os_Unlock_Device(device);
    return ret;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues perform_Repopulate_Physical_Element(const tDevice* M_NONNULL device,
                                                                         bool                     pollForProgress)
{
    eReturnValues ret       = NOT_SUPPORTED;
    uint64_t      depopTime = UINT64_C(0);
    if (is_Repopulate_Feature_Supported(device, &depopTime))
    {
        if (device->deviceVerbosity >= VERBOSITY_DEFAULT)
        {
            print_Depop_Start(depopTime, REPOP_OPERATION_STRING);
        }
        ret = repopulate_Elements(device);
        if (ret != SUCCESS)
        {
            if (get_Device_DriveType(device) == SCSI_DRIVE)
            {
                ret = check_Depop_Command_Result_SCSI(device, ret, REPOP_OPERATION_STRING, UINT32_MAX, 0);
            }
            else if (get_Device_DriveType(device) == ATA_DRIVE)
            {
                ret = check_Depop_Command_Result_ATA(device, ret, REPOP_OPERATION_STRING, UINT32_MAX, 0);
            }
        }
        else
        {
            if (pollForProgress)
            {
                ret = poll_Depop_Progress(device, REPOP_OPERATION_STRING);
            }
        }
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
OPENSEA_OPERATIONS_API eReturnValues get_Number_Of_LBA_Status_Descriptors(const tDevice* M_NONNULL device,
                                                                          uint64_t* M_NONNULL      numberOfDescriptors)
{
    eReturnValues ret = NOT_SUPPORTED;
    DISABLE_NONNULL_COMPARE
    if (numberOfDescriptors == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }
    RESTORE_NONNULL_COMPARE
    DECLARE_ZERO_INIT_ARRAY(uint8_t, sectorBuffer, LEGACY_DRIVE_SEC_SIZE);
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        uint32_t logSize = UINT32_C(0);
        ret              = get_ATA_Log_Size(device, ATA_LOG_LBA_STATUS, &logSize, true, false);
        if (ret == SUCCESS)
        {
            ret = get_ATA_Log(device, ATA_LOG_LBA_STATUS, M_NULLPTR, M_NULLPTR, true, false, true, sectorBuffer,
                              LEGACY_DRIVE_SEC_SIZE, M_NULLPTR, 0, 0);
            *numberOfDescriptors =
                M_BytesTo8ByteValue(sectorBuffer[7], sectorBuffer[6], sectorBuffer[5], sectorBuffer[4], sectorBuffer[3],
                                    sectorBuffer[2], sectorBuffer[1], sectorBuffer[0]);
        }
        else
        {
            *numberOfDescriptors = 0;
        }
    }
    else // if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        *numberOfDescriptors = 0;
        ret                  = NOT_SUPPORTED;
    }
    return ret;
}

//! \def ATA_LBA_STATUS_DESCRIPTOR_SIZE
//! \brief Number of bytes for each LBA status descriptor returned by the drive.
#define ATA_LBA_STATUS_DESCRIPTOR_SIZE 16

//! \def ATA_LBA_STATUS_DESCRIPTORS_PER_SECTOR
//! \brief Number of LBA status descriptors that can fit in a sector, accounting for the 16 byte header at the start of
//! the sector.
#define ATA_LBA_STATUS_DESCRIPTORS_PER_SECTOR ((LEGACY_DRIVE_SEC_SIZE / ATA_LBA_STATUS_DESCRIPTOR_SIZE) - 1)

M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_LBA_Status_Descriptors(const tDevice* M_NONNULL device,
                                                                uint64_t                 numberOfDescriptorsExpected,
                                                                ptrLbaStatusDescriptor M_NONNULL descriptorList)
{
    eReturnValues ret = NOT_SUPPORTED;
    DISABLE_NONNULL_COMPARE
    if (descriptorList == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }
    RESTORE_NONNULL_COMPARE
    uint32_t getLbaStatusDataSize =
        M_STATIC_CAST(uint32_t, numberOfDescriptorsExpected / ATA_LBA_STATUS_DESCRIPTORS_PER_SECTOR) *
        LEGACY_DRIVE_SEC_SIZE;
    // need an extra sector for the remaining descriptors
    if (numberOfDescriptorsExpected % ATA_LBA_STATUS_DESCRIPTORS_PER_SECTOR != 0)
    {
        getLbaStatusDataSize += LEGACY_DRIVE_SEC_SIZE;
    }
    if (getLbaStatusDataSize > M_STATIC_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE) * M_STATIC_CAST(uint32_t, UINT16_MAX))
    {
        printf("WARNING: Drive expected %" PRIu64 " elements which exceed max page count.\n",
               numberOfDescriptorsExpected);
        getLbaStatusDataSize = M_STATIC_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE) * M_STATIC_CAST(uint32_t, UINT16_MAX);
    }
    errno                       = 0;
    size_t descriptorBufferSize = uint32_to_sizet(getLbaStatusDataSize) + uint16_to_sizet(LEGACY_DRIVE_SEC_SIZE);
    if (errno == ERANGE)
    {
        // not enough space to read this with size_t limitation of memory allocation.
        return MEMORY_FAILURE;
    }
    // Note we read not only descriptors but also page 0 which is header
    uint8_t* descriptorBuffer = C_CAST(
        uint8_t*, safe_calloc_aligned(descriptorBufferSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (descriptorBuffer != M_NULLPTR)
    {
        uint64_t numberOfDescriptorsReturned = UINT64_C(0);
        if (get_Device_DriveType(device) == ATA_DRIVE)
        {
            ret = get_ATA_Log(device, ATA_LOG_LBA_STATUS, M_NULLPTR, M_NULLPTR, true, false, true, descriptorBuffer,
                              getLbaStatusDataSize + LEGACY_DRIVE_SEC_SIZE, M_NULLPTR, 0, 0);
            if (ret == SUCCESS)
            {
                // parse out the descriptors
                for (uint32_t page = 1; page < 1U + (getLbaStatusDataSize / LEGACY_DRIVE_SEC_SIZE); ++page)
                {
                    for (uint16_t pageOffset = ATA_LBA_STATUS_DESCRIPTOR_SIZE; pageOffset < LEGACY_DRIVE_SEC_SIZE;
                         pageOffset += ATA_LBA_STATUS_DESCRIPTOR_SIZE)
                    {
                        uint64_t bufferOffset =
                            ((M_STATIC_CAST(uint64_t, page) * M_STATIC_CAST(uint64_t, LEGACY_DRIVE_SEC_SIZE)) +
                             M_STATIC_CAST(uint64_t, pageOffset));
                        if (numberOfDescriptorsReturned < numberOfDescriptorsExpected)
                        {
                            descriptorList[numberOfDescriptorsReturned].startLba = M_BytesTo8ByteValue(
                                descriptorBuffer[bufferOffset + 7], descriptorBuffer[bufferOffset + 6],
                                descriptorBuffer[bufferOffset + 5], descriptorBuffer[bufferOffset + 4],
                                descriptorBuffer[bufferOffset + 3], descriptorBuffer[bufferOffset + 2],
                                descriptorBuffer[bufferOffset + 1], descriptorBuffer[bufferOffset + 0]);
                            descriptorList[numberOfDescriptorsReturned].numberOfLbas = M_BytesTo4ByteValue(
                                descriptorBuffer[bufferOffset + 11], descriptorBuffer[bufferOffset + 10],
                                descriptorBuffer[bufferOffset + 9], descriptorBuffer[bufferOffset + 8]);
                            descriptorList[numberOfDescriptorsReturned].lbaAccessibility =
                                C_CAST(eLbaAccessibility,
                                       get_8bit_range_uint16(M_BytesTo2ByteValue(descriptorBuffer[bufferOffset + 13],
                                                                                 descriptorBuffer[bufferOffset + 12]),
                                                             4, 1));
                            descriptorList[numberOfDescriptorsReturned].trimStatus =
                                M_ToBool(M_BytesTo2ByteValue(descriptorBuffer[bufferOffset + 13],
                                                             descriptorBuffer[bufferOffset + 12]) &
                                         BIT0);
                            if (descriptorList[numberOfDescriptorsReturned].numberOfLbas == 0)
                            {
                                printf("WARNING: Drive expected %" PRIu64
                                       " elements, but empty descriptor was returned\n",
                                       numberOfDescriptorsExpected);
                                break;
                            }
                            ++numberOfDescriptorsReturned;
                        }
                        else
                        {
                            printf("WARNING: Drive expected %" PRIu64 " elements, but extra were returned\n",
                                   numberOfDescriptorsExpected);
                            break;
                        }
                    }
                }
                ret = SUCCESS;
            }
        }
        else // if (get_Device_DriveType(device) == SCSI_DRIVE)
        {
            ret = NOT_SUPPORTED;
        }
        safe_free_aligned(&descriptorBuffer);
    }
    else
    {
        ret = MEMORY_FAILURE;
    }
    return ret;
}

M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_LBA_Status_Descriptors(uint64_t                         numberOfDescriptors,
                                                        ptrLbaStatusDescriptor M_NONNULL elementList)
{
    print_str("\nStart LBA\tNo. of LBA\tLBA Accessibility             \tTrim Status\n");
    print_str("---------------------------------------------------------------------------\n");
    for (uint64_t descriptorIter = UINT64_C(0); descriptorIter < numberOfDescriptors; ++descriptorIter)
    {
#define LBA_ACCESSIBILITY_STRING_MAX_LEN 30
        DECLARE_ZERO_INIT_ARRAY(char, lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN);
        switch (elementList[descriptorIter].lbaAccessibility)
        {
        case LBA_ACCESSIBILITY_NOT_REPORTED:
            if (0 !=
                safe_strcpy(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "Not implemented or reported"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Not implemented or reported\" to lbaAccessibilityString for %s "
                                       "(Likely truncation)\n",
                                       __func__);
                }
            break;
        case LBA_ACCESSIBILITY_UNACCESSIBLE:
            if (0 !=
                safe_strcpy(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "Unable to be read or written"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"Unable to be read or written\" to lbaAccessibilityString for "
                                       "%s (Likely truncation)\n",
                                       __func__);
                }
            break;
        case LBA_ACCESSIBILITY_READ_ONLY:
            if (0 != safe_strcpy(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "Read-only"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Read-only\" to lbaAccessibilityString for %s (Likely truncation)\n", __func__);
                }
            break;
        case LBA_ACCESSIBILITY_WITH_RISK:
            if (0 != safe_strcpy(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "At risk of inaccessible"))
                M_UNLIKELY
                {
                    print_error_format("Error copying \"At risk of inaccessible\" to lbaAccessibilityString for %s "
                                       "(Likely truncation)\n",
                                       __func__);
                }
            break;
        case LBA_ACCESSIBILITY_READ_ONLY_WITH_RISK:
            if (0 != safe_strcpy(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "Read-Only With Risk"))
                M_UNLIKELY
                {
                    print_error_format(
                        "Error copying \"Read-Only With Risk\" to lbaAccessibilityString for %s (Likely truncation)\n",
                        __func__);
                }
            break;
        default:
            if (0 > snprintf_err_handle(lbaAccessibilityString, LBA_ACCESSIBILITY_STRING_MAX_LEN, "Unknown (%u)",
                                        elementList[descriptorIter].lbaAccessibility))
            {
                perror("Error formatting LBA accessibility string (likely truncation)");
            }
            break;
        }
        char trimStatusChar = elementList[descriptorIter].trimStatus ? 'Y' : 'N';
        printf("%12" PRIu64 "\t%10" PRIu32 " \t%-30s\t%c\n", elementList[descriptorIter].startLba,
               elementList[descriptorIter].numberOfLbas, lbaAccessibilityString, trimStatusChar);
    }
}
