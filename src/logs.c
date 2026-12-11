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
#include "secure_file.h"
#include "string_utils.h"
#include "time_utils.h"
#include "type_conversion.h"

#include "ata_helper_func.h"
#include "defect.h"
#include "dst.h"
#include "logs.h"
#include "nvme_helper.h"
#include "nvme_operations.h"
#include "operations_Common.h"
#include "scsi_helper_func.h"
#include "smart.h"
#include "vendor/seagate/seagate_ata_types.h"
#include "vendor/seagate/seagate_scsi_types.h"

// Idea: Try to recursively call this with identify commands to retry up to 5 times to get a valid SN or ID before
// returning unknown
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API const char* M_NULLABLE get_Drive_ID_For_Logfile_Name(const tDevice* M_NONNULL device)
{

    if (device != M_NULLPTR)
    {
        // Try SN first
        if ((get_Device_InterfaceType(device) == USB_INTERFACE ||
             get_Device_InterfaceType(device) == IEEE_1394_INTERFACE) &&
            safe_strnlen(device->drive_info.bridge_info.childDriveSN, SERIAL_NUM_LEN) > 0)
        {
            return device->drive_info.bridge_info.childDriveSN;
        }
        else if (safe_strnlen(device->drive_info.serialNumber, SERIAL_NUM_LEN) > 0)
        {
            return device->drive_info.serialNumber;
        }
        else
        {
            return "Unknown";
        }
    }
    else
    {
        return M_NULLPTR;
    }
}

M_PARAM_RO(1)
M_PARAM_RW(2)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
M_NULL_TERM_STRING(6)
M_PARAM_RO(6)
OPENSEA_OPERATIONS_API eReturnValues create_And_Open_Secure_Log_File_Dev_EZ(
    const tDevice* M_NONNULL              device,
    secureFileInfo* M_NONNULL* M_NULLABLE file,                    /*required*/
    eLogFileNamingConvention              logFileNamingConvention, /*required*/
    const char* M_NULLABLE logPath, // optional /*requested path to output to. Will be checked for security. If
                                    // NULL, current directory will be used*/
    const char* M_NULLABLE logName, // optional /*name of the log file from the drive, FARM, DST, etc*/
    const char* M_NULLABLE logExt   // optional /*extension for the log file. If NULL, set to .bin*/
)
{
    return create_And_Open_Secure_Log_File(get_Drive_ID_For_Logfile_Name(device),
                                           safe_strlen(get_Drive_ID_For_Logfile_Name(device)), file,
                                           logFileNamingConvention, logPath, safe_strnlen(logPath, OPENSEA_PATH_MAX),
                                           logName, safe_strlen(logName), logExt, safe_strlen(logExt));
}

OPENSEA_OPERATIONS_API eReturnValues create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
    const tDevice* M_NONNULL device, secureFileInfo* M_NONNULL* M_NULLABLE file,
    eLogFileNamingConvention logFileNamingConvention, const char* M_NULLABLE logPath,
    const char* M_NULLABLE logName, const char* M_NULLABLE logExt)
{
#if defined(OPENSEA_BINARY_DEVICE_LOG_POLICY_API)
    const char* identifier = get_Drive_ID_For_Logfile_Name(device);
    return create_And_Open_Secure_Binary_Device_Log_File(
        identifier, safe_strlen(identifier), file, logFileNamingConvention, logPath,
        safe_strnlen(logPath, OPENSEA_PATH_MAX), logName, safe_strlen(logName), logExt, safe_strlen(logExt));
#else
    return create_And_Open_Secure_Log_File_Dev_EZ(device, file, logFileNamingConvention, logPath, logName, logExt);
#endif
}

M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_ATA_Log_Size(const tDevice* M_NONNULL device,
                                                      uint8_t                  logAddress,
                                                      uint32_t* M_NONNULL      logFileSize,
                                                      bool                     gpl,
                                                      bool                     smart)
{
    eReturnValues ret        = NOT_SUPPORTED; // assume the log is not supported
    bool          foundInGPL = false;

#ifdef _DEBUG
    printf("%s: logAddress %d, gpl=%s, smart=%s\n", __FUNCTION__, logAddress, gpl ? "true" : "false",
           smart ? "true" : "false");
#endif

    uint8_t* logBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (logBuffer == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    *logFileSize = 0; // make sure we set this to zero in case we don't find it.
    if (gpl && device->drive_info.ata_Options
                   .generalPurposeLoggingSupported) // greater than one means check for it in the GPL directory
    {
        // first, check to see if the log is in the GPL directory.
        if (send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_DIRECTORY, 0, logBuffer, LEGACY_DRIVE_SEC_SIZE, 0) == SUCCESS)
        {
            *logFileSize = get_ATA_Log_Size_From_Directory(logBuffer, logAddress);
            if (*logFileSize > 0)
            {
                ret        = SUCCESS;
                foundInGPL = true;
            }
            else
            {
#ifdef _DEBUG
                print_str("\t Didn't find it in GPL\n");
#endif
            }
        }
    }
    else
    {
#ifdef _DEBUG
        printf("\t generalPurposeLoggingSupported=%d\n", device->drive_info.ata_Options.generalPurposeLoggingSupported);
#endif
    }
    if (smart && !foundInGPL)
    {
        if (gpl)
        {
            // if we already tried the GPL buffer, make sure we clean it back up before we check again just to be safe.
            if (0 != safe_memset(logBuffer, LEGACY_DRIVE_SEC_SIZE, 0, LEGACY_DRIVE_SEC_SIZE))
            {
                safe_free_aligned(&logBuffer);
                return MEMORY_FAILURE;
            }
        }
        if (ata_SMART_Read_Log(device, ATA_LOG_DIRECTORY, logBuffer, LEGACY_DRIVE_SEC_SIZE) == SUCCESS)
        {
            *logFileSize = get_ATA_Log_Size_From_Directory(logBuffer, logAddress);
            if (*logFileSize > UINT32_C(0))
            {
                ret = SUCCESS;
            }
        }
        else if (is_SMART_Enabled(device) && is_SMART_Error_Logging_Supported(device))
        {
            // The directory log is marked as optional and is supposed to return aborted IF the drive does not support
            // multi-sector logs. Only do this for summary error, self-test log, and selective
            // self-test log
            // Note: Comprehensive SMART error log removed from here. Spec says drive may support between 2 and 51 sectors/blocks
            // of data for that log. That automatically defeats the purpose of this check where only logs 512B are supported.
            // For a drive supporting a 2 sector version, this will be handled by the drive supporting the read of the log
            // directory!
            switch (logAddress)
            {
            case ATA_LOG_SUMMARY_SMART_ERROR_LOG:
                *logFileSize = UINT32_C(512);
                break;
            case ATA_LOG_SMART_SELF_TEST_LOG:
                if (is_Self_Test_Supported(device))
                {
                    *logFileSize = UINT32_C(512);
                }
                break;
            case ATA_LOG_SELECTIVE_SELF_TEST_LOG:
                if (is_Self_Test_Supported(device) && is_Selective_Self_Test_Supported(device))
                {
                    *logFileSize = UINT32_C(512);
                }
                break;
            default:
                *logFileSize = UINT32_C(0);
                break;
            }
            if (*logFileSize > 0)
            {
                ret = SUCCESS;
            }
        }
    }
    safe_free_aligned(&logBuffer);
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(4)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Log_Size(const tDevice* M_NONNULL device,
                                                       uint8_t                  logPage,
                                                       uint8_t                  logSubPage,
                                                       uint32_t* M_NONNULL      logFileSize)
{
    eReturnValues ret = NOT_SUPPORTED; // assume the log is not supported
    uint8_t*      logBuffer =
        M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(SCSI_LOG_SUPPORTED_SUBPAGES_MAX_LENGTH, sizeof(uint8_t),
                                                         device->os_info.minimumAlignment));
    if (logBuffer == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    *logFileSize = 0;
    // first check that the logpage is supported
    if (logSubPage != 0 &&
        SUCCESS == scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, LP_SUPPORTED_LOG_PAGES_AND_SUBPAGES, 0xFF,
                                      0, logBuffer, SCSI_LOG_SUPPORTED_SUBPAGES_MAX_LENGTH))
    {
        // validate the page code and subpage code
        uint8_t pageCode    = get_bit_range_uint8(logBuffer[0], 5, 0);
        uint8_t subpageCode = logBuffer[1];
        bool    spf         = M_ToBool(logBuffer[0] & BIT6);
        if (spf && pageCode == LP_SUPPORTED_LOG_PAGES_AND_SUBPAGES && subpageCode == 0xFF)
        {
            uint32_t pageSupportIter = UINT32_C(0);
            uint32_t pageLen         = M_STATIC_CAST(uint32_t, M_BytesTo2ByteValue(logBuffer[2], logBuffer[3])) +
                               SCSI_LOG_PARAMETER_HEADER_LENGTH;
            // Cap one below the buffer end: each iteration reads a 2-byte (page,subpage) pair,
            // so the last valid starting index is buffer_size - 2.
            pageLen = M_Min(pageLen, M_STATIC_CAST(uint32_t, SCSI_LOG_SUPPORTED_SUBPAGES_MAX_LENGTH) - UINT32_C(1));
            // search the buffer for the page we want
            for (pageSupportIter = SCSI_LOG_PARAMETER_HEADER_LENGTH; pageSupportIter < pageLen; pageSupportIter += 2)
            {
                if (logBuffer[pageSupportIter] == logPage && logBuffer[pageSupportIter + 1] == logSubPage)
                {
                    ret = SUCCESS;
                    break;
                }
            }
        }
        else
        {
            // the device did not return the data that is was asked to, so it does not appear subpages are supported at
            // all since this is only looking on this page for subpages, call this page not supported since the returned
            // list was not as expected
            ret          = NOT_SUPPORTED;
            *logFileSize = 0;
        }
    }
    else if (logSubPage == 0 &&
             SUCCESS == scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, LP_SUPPORTED_LOG_PAGES, 0, 0,
                                           logBuffer, SCSI_LOG_SUPPORTED_PAGES_MAX_LENGTH))
    {
        uint32_t pageSupportIter = UINT32_C(0);
        uint32_t pageLen =
            M_STATIC_CAST(uint32_t, M_BytesTo2ByteValue(logBuffer[2], logBuffer[3])) + SCSI_LOG_PARAMETER_HEADER_LENGTH;
        pageLen = M_Min(pageLen, M_STATIC_CAST(uint32_t, SCSI_LOG_SUPPORTED_PAGES_MAX_LENGTH));
        // search the buffer for the page we want
        for (pageSupportIter = SCSI_LOG_PARAMETER_HEADER_LENGTH; pageSupportIter < pageLen; ++pageSupportIter)
        {
            if (logBuffer[pageSupportIter] == logPage)
            {
                ret = SUCCESS;
                break;
            }
        }
    }
    // we know the page is supported, but to get the size, we need to try reading it.
    if (ret == SUCCESS)
    {
        if (0 !=
            safe_memset(logBuffer, SCSI_LOG_SUPPORTED_SUBPAGES_MAX_LENGTH, 0, SCSI_LOG_SUPPORTED_SUBPAGES_MAX_LENGTH))
        {
            safe_free_aligned(&logBuffer);
            return MEMORY_FAILURE;
        }
        // only requesting the header since this should get us the total length.
        // If this fails, we return success, but a size of zero. This shouldn't happen, but there are firmware bugs...
        if (scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, logPage, logSubPage, 0, logBuffer,
                               SCSI_LOG_PARAMETER_HEADER_LENGTH) == SUCCESS)
        {
            // validate the page code and subpage code
            uint8_t pageCode    = get_bit_range_uint8(logBuffer[0], 5, 0);
            uint8_t subpageCode = logBuffer[1];
            bool    spf         = M_ToBool(logBuffer[0] & BIT6);
            if ((logSubPage != 0 && spf && pageCode == logPage && subpageCode == logSubPage) ||
                (pageCode == logPage && !spf && subpageCode == 0))
            {
                *logFileSize = C_CAST(uint32_t, M_BytesTo2ByteValue(logBuffer[2], logBuffer[3]) +
                                                    SCSI_LOG_PARAMETER_HEADER_LENGTH);
            }
            else
            {
                // not the page we requested, return NOT_SUPPORTED
                ret          = NOT_SUPPORTED;
                *logFileSize = 0;
            }
        }
        else // trust that the page is supported, but this method of getting the size is broken on this firmware/device
        {
            *logFileSize =
                UINT16_MAX; // maximum transfer for a log page, so return this so that the page can at least be read....
        }
    }
    safe_free_aligned(&logBuffer);
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_VPD_Page_Size(const tDevice* M_NONNULL device,
                                                            uint8_t                  vpdPage,
                                                            uint32_t* M_NONNULL      vpdPageSize)
{
    eReturnValues ret             = NOT_SUPPORTED; // assume the page is not supported
    uint32_t      vpdBufferLength = INQ_RETURN_DATA_LENGTH;
    uint8_t*      vpdBuffer       = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(vpdBufferLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (vpdBuffer == M_NULLPTR)
    {
        if (VERBOSITY_QUIET < device->deviceVerbosity)
        {
            perror("Calloc failure!\n");
        }
        return MEMORY_FAILURE;
    }
    *vpdPageSize = 0;
    if (SUCCESS == scsi_Inquiry(device, vpdBuffer, vpdBufferLength, SUPPORTED_VPD_PAGES, true, false))
    {
        // now search the returned buffer for the requested page code
        uint32_t vpdIter    = SCSI_VPD_PAGE_HEADER_LENGTH;
        uint16_t pageLength = M_BytesTo2ByteValue(vpdBuffer[2], vpdBuffer[3]);
        for (vpdIter = SCSI_VPD_PAGE_HEADER_LENGTH;
             vpdIter < UINT16_MAX && vpdIter <= C_CAST(uint32_t, pageLength + SCSI_VPD_PAGE_HEADER_LENGTH) &&
             vpdIter < vpdBufferLength;
             vpdIter++)
        {
            if (vpdBuffer[vpdIter] == vpdPage)
            {
                ret = SUCCESS;
                break;
            }
        }
        if (ret == SUCCESS)
        {
            if (0 != safe_memset(vpdBuffer, vpdBufferLength, 0, vpdBufferLength))
            {
                perror("Error clearing VPD buffer before reading VPD page\n");
                safe_free_aligned(&vpdBuffer);
                return MEMORY_FAILURE;
            }
            // read the page so we can see how large it is.
            if (SUCCESS == scsi_Inquiry(device, vpdBuffer, vpdBufferLength, vpdPage, true, false))
            {
                *vpdPageSize =
                    C_CAST(uint32_t, M_BytesTo2ByteValue(vpdBuffer[2], vpdBuffer[3]) + SCSI_VPD_PAGE_HEADER_LENGTH);
            }
        }
    }
    safe_free_aligned(&vpdBuffer);
    return ret;
}

// If device is older than SCSI2, DBD is not available and will be limited to 6 byte command
// checking for this for old drives that may support mode pages, but not the dbd bit properly
// Earlier than SCSI 2, RBC devices, and CCS compliant devices are assumed to only support mode sense 6 commands.
M_PARAM_RO(1)
static bool use_6B_SCSI_Mode(const tDevice* M_NONNULL device, M_ATTR_UNUSED uint8_t modePage, uint8_t subpage)
{
    bool sixByte = false;
    if (device->drive_info.scsiVersion < SCSI_VERSION_SCSI2 ||
        get_bit_range_uint8(device->drive_info.scsiVpdData.inquiryData[0], 4, 0) ==
            PERIPHERAL_SIMPLIFIED_DIRECT_ACCESS_DEVICE ||
        get_bit_range_uint8(device->drive_info.scsiVpdData.inquiryData[3], 3, 0) == INQ_RESPONSE_FMT_CCS ||
        device->drive_info.passThroughHacks.scsiHacks.mode6bytes ||
        (device->drive_info.passThroughHacks.scsiHacks.useMode6BForSubpageZero && subpage == 0))
    {
        sixByte = true;
    }
    return sixByte;
}

// modePageSize includes any blockdescriptors that may be present
M_PARAM_RO(1)
M_PARAM_WO(5)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Mode_Page_Size(const tDevice* M_NONNULL device,
                                                             eScsiModePageControl     mpc,
                                                             uint8_t                  modePage,
                                                             uint8_t                  subpage,
                                                             uint32_t* M_NONNULL      modePageSize)
{
    eReturnValues ret        = NOT_SUPPORTED; // assume the page is not supported
    uint32_t      modeLength = MODE_PARAMETER_HEADER_10_LEN + SHORT_LBA_BLOCK_DESCRIPTOR_LEN;
    bool          sixByte    = use_6B_SCSI_Mode(device, modePage, subpage);
    bool          retriedMP6 = false; // only for automatic hack
    if ((device->drive_info.passThroughHacks.scsiHacks.noModePages) ||
        (subpage > 0 && device->drive_info.passThroughHacks.scsiHacks.noModeSubPages))
    {
        return NOT_SUPPORTED;
    }

    if (sixByte)
    {
        modeLength = MODE_PARAMETER_HEADER_6_LEN + SHORT_LBA_BLOCK_DESCRIPTOR_LEN;
    }
    uint8_t* modeBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(modeLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (modeBuffer == M_NULLPTR)
    {
        if (VERBOSITY_QUIET < device->deviceVerbosity)
        {
            perror("Calloc failure!\n");
        }
        return MEMORY_FAILURE;
    }
    *modePageSize = 0;
    if (!sixByte)
    {
        bool longlba = false;
        if (return_Device_MaxLba(device) > UINT32_MAX)
        {
            longlba    = true;
            modeLength = MODE_PARAMETER_HEADER_10_LEN + LONG_LBA_BLOCK_DESCRIPTOR_LEN;
        }
        if (SUCCESS == scsi_Mode_Sense_10(device, modePage, modeLength, subpage, false, longlba, mpc, modeBuffer))
        {
            uint16_t modeDataLen = UINT16_C(0);
            get_mode_param_header_10_fields(modeBuffer, modeLength, &modeDataLen, M_NULLPTR, M_NULLPTR, M_NULLPTR,
                                            M_NULLPTR);
            *modePageSize = M_STATIC_CAST(uint32_t, modeDataLen) + UINT32_C(2);
            ret           = SUCCESS;
        }
        else
        {
            if (is_Invalid_Opcode(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
            {
                sixByte    = true;
                modeLength = MODE_PARAMETER_HEADER_6_LEN + SHORT_LBA_BLOCK_DESCRIPTOR_LEN;
                // reallocate memory!
                uint8_t* temp = C_CAST(uint8_t*, safe_reallocf_aligned(C_CAST(void**, &modeBuffer), 0, modeLength,
                                                                       get_Device_IO_Minimum_Alignment(device)));
                if (temp == M_NULLPTR)
                {
                    return MEMORY_FAILURE;
                }
                modeBuffer = temp;
            }
            else if (is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
            {
                // could be a mode page is not supported, or MPC is not a correct value, among other errors
                // Try checking sense key specific
                // NOLINTBEGIN(bugprone-branch-clone)
                // Turning off clang-tidy as these if/else need to be evaluated in the written order for how this
                // works.-TJE
                senseDataFields senseFields;
                M_INITIALIZE_STRUCTURE(&senseFields, sizeof(senseDataFields));
                get_Sense_Data_Fields(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN, &senseFields);
                if (senseFields.senseKeySpecificInformation.type == SENSE_KEY_SPECIFIC_FIELD_POINTER)
                {
                    // if we are getting a sense key specific field pointer, this is a SAS drive and there is no need to
                    // retry anything. set this hack to valid as there is no need to retry the 6 byte command
                    ret = NOT_SUPPORTED;
                }
                else if (subpage == 0 && !device->drive_info.passThroughHacks.scsiHacks.useMode6BForSubpageZero &&
                         device->drive_info.passThroughHacks.scsiHacks.mp6sp0Success == 0)
                {
                    // this hack has not already been tested for, so retry with mode sense 6
                    sixByte    = true;
                    retriedMP6 = true;
                }
                else
                {
                    ret = NOT_SUPPORTED;
                }
                // NOLINTEND(bugprone-branch-clone)
            }
            else
            {
                ret = FAILURE;
            }
        }
    }
    if (sixByte) // not an else because in the above if, we can retry the command as 6 byte if it doesn't work.
    {
        if (SUCCESS ==
            scsi_Mode_Sense_6(
                device, modePage, C_CAST(uint8_t, modeLength), subpage, false, mpc,
                modeBuffer)) // don't disable block descriptors here since this is mostly to support old drives.
        {
            uint8_t modeDataLen = UINT8_C(0);
            get_mode_param_header_6_fields(modeBuffer, modeLength, &modeDataLen, M_NULLPTR, M_NULLPTR, M_NULLPTR);
            *modePageSize = M_STATIC_CAST(uint32_t, modeDataLen) + UINT32_C(1);
            ret           = SUCCESS;
        }
    }
    // if we are here and this hack has not already been validated, then validate it to skip future retries.
    if (retriedMP6 && ret == SUCCESS && device->drive_info.passThroughHacks.scsiHacks.mp6sp0Success > 0 &&
        !is_Empty(modeBuffer, modeLength))
    {
        set_Hack_SCSI_Mode6B_For_Subpage_Zero(M_CONST_CAST(tDevice*, device), true, PH_BY_PROBE);
    }
    safe_free_aligned(&modeBuffer);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
M_NULL_TERM_STRING(6)
M_PARAM_RO(6)
M_NONNULL_IF_NONZERO_PARAM(8, 9)
M_PARAM_WO_SIZE(8, 9)
M_NULL_TERM_STRING(10)
M_PARAM_RO(10)
M_PARAM_WO(11)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Mode_Page(const tDevice* M_NONNULL device,
                                                        eScsiModePageControl     mpc,
                                                        uint8_t                  modePage,
                                                        uint8_t                  subpage,
                                                        const char* M_NULLABLE   logName,
                                                        const char* M_NULLABLE   fileExtension,
                                                        bool                     toBuffer,
                                                        uint8_t* M_NULLABLE      myBuf,
                                                        uint32_t                 bufSize,
                                                        const char* M_NULLABLE   filePath,
                                                        bool* M_NULLABLE         used6ByteCmd)
{
    eReturnValues ret        = NOT_SUPPORTED; // assume the page is not supported
    uint32_t      modeLength = UINT32_C(0);
    bool          retriedMP6 = false; // only for automatic hack
    if ((device->drive_info.passThroughHacks.scsiHacks.noModePages) ||
        (subpage > 0 && device->drive_info.passThroughHacks.scsiHacks.noModeSubPages))
    {
        return NOT_SUPPORTED;
    }
    if (toBuffer)
    {
        modeLength = bufSize;
        ret        = SUCCESS;
    }
    else if (SUCCESS != get_SCSI_Mode_Page_Size(device, mpc, modePage, subpage, &modeLength))
    {
        return ret;
    }
    bool     sixByte    = use_6B_SCSI_Mode(device, modePage, subpage);
    uint8_t* modeBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(modeLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (modeBuffer == M_NULLPTR)
    {
        if (VERBOSITY_QUIET < device->deviceVerbosity)
        {
            perror("Calloc failure!\n");
        }
        return MEMORY_FAILURE;
    }
    if (!sixByte)
    {
        // do not disable block descriptor for consistency between mode sense 6 and 10.
        bool longlba = false;
        if (return_Device_MaxLba(device) > UINT32_MAX)
        {
            longlba = true;
        }
        if (SUCCESS == scsi_Mode_Sense_10(device, modePage, modeLength, subpage, false, longlba, mpc, modeBuffer))
        {
            secureFileInfo* fpmp       = M_NULLPTR;
            bool            fileOpened = false;
            ret                        = SUCCESS;
            if (used6ByteCmd != M_NULLPTR)
            {
                *used6ByteCmd = false;
            }

            if (modePage == MP_RETURN_ALL_PAGES || subpage == MP_SP_ALL_SUBPAGES)
            {
                // TODO: Consider a different validation routine...loop through the buffer and validate multiple pages
                // were found?
            }
            else
            {
                // validate the correct page was returned!
                uint16_t modeDataLen  = UINT16_C(0);
                uint16_t blockDescLen = UINT16_C(0);
                get_mode_param_header_10_fields(modeBuffer, modeLength, &modeDataLen, M_NULLPTR, M_NULLPTR, M_NULLPTR,
                                                &blockDescLen);
                if (modeDataLen > 0 &&
                    modePage == get_bit_range_uint8(modeBuffer[MODE_PARAMETER_HEADER_10_LEN + blockDescLen], 5, 0))
                {
                    if (subpage > 0)
                    {
                        // validate we received a subpage correctly
                        if (modeBuffer[MODE_PARAMETER_HEADER_10_LEN + blockDescLen] & BIT6)
                        {
                            if (subpage != modeBuffer[MODE_PARAMETER_HEADER_10_LEN + blockDescLen + 1])
                            {
                                // subpage value does not match the request
                                ret = FAILURE;
                            }
                        }
                        else
                        {
                            ret = FAILURE;
                        }
                    }
                }
                else
                {
                    // page code already does not match!
                    // consider this a failure!
                    ret = FAILURE;
                }
            }
            if (!toBuffer && !fileOpened && ret != FAILURE)
            {
                if (SUCCESS == create_And_Open_Secure_Log_File_Dev_EZ(device, &fpmp, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, logName, fileExtension))
                {
                    fileOpened = true;
                }
                else
                {
                    if (fpmp != M_NULLPTR && fpmp->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ret;
                }
            }
            if (fileOpened && ret != FAILURE)
            {
                // write the mode page to a file
                if (SEC_FILE_SUCCESS !=
                    secure_Write_File(fpmp, modeBuffer, modeLength, sizeof(uint8_t), modeLength, M_NULLPTR))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        perror("Error writing mode data to a file!\n");
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                    {
                        print_str("Error closing file!\n");
                    }
                    fileOpened = false;
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ERROR_WRITING_FILE;
                }
            }
            if (toBuffer && ret != FAILURE)
            {
                if (0 != safe_memcpy(myBuf, bufSize, modeBuffer, modeLength))
                {
                    return BAD_PARAMETER;
                }
            }
            if (fileOpened)
            {
                if (SEC_FILE_SUCCESS != secure_Flush_File(fpmp))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        perror("Error flushing data!\n");
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                    {
                        print_str("Error closing file!\n");
                    }
                    fileOpened = false;
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ERROR_WRITING_FILE;
                }

                if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                {
                    print_str("Error closing file!\n");
                }
                fileOpened = false;
                free_Secure_File_Info(&fpmp);
            }
        }
        else
        {
            if (is_Invalid_Opcode(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
            {
                sixByte    = true;
                modeLength = MODE_PARAMETER_HEADER_6_LEN + SHORT_LBA_BLOCK_DESCRIPTOR_LEN;
                // reallocate memory!
                uint8_t* temp = C_CAST(uint8_t*, safe_reallocf_aligned(C_CAST(void**, &modeBuffer), 0, modeLength,
                                                                       get_Device_IO_Minimum_Alignment(device)));
                if (temp == M_NULLPTR)
                {
                    return MEMORY_FAILURE;
                }
                modeBuffer = temp;
            }
            else if (is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
            {
                // could be a mode page is not supported, or MPC is not a correct value, among other errors
                // Try checking sense key speciic
                // NOLINTBEGIN(bugprone-branch-clone)
                // Turning off clang-tidy as these if/else need to be evaluated in this order for how this is meant to
                // work-TJE
                senseDataFields senseFields;
                M_INITIALIZE_STRUCTURE(&senseFields, sizeof(senseDataFields));
                get_Sense_Data_Fields(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN, &senseFields);
                if (senseFields.senseKeySpecificInformation.type == SENSE_KEY_SPECIFIC_FIELD_POINTER)
                {
                    // if we are getting a sense key specific field pointer, this is a SAS drive and there is no need to
                    // retry anthing. set this hack to valid as there is no need to retry the 6 byte command
                    ret = NOT_SUPPORTED;
                }
                else if (subpage == 0 && !device->drive_info.passThroughHacks.scsiHacks.useMode6BForSubpageZero &&
                         device->drive_info.passThroughHacks.scsiHacks.mp6sp0Success == 0)
                {
                    // this hack has not already been tested for, so retry with mode sense 6
                    sixByte    = true;
                    retriedMP6 = true;
                }
                else
                {
                    ret = NOT_SUPPORTED;
                }
                // NOLINTEND(bugprone-branch-clone)
            }
            else
            {
                ret = FAILURE;
            }
        }
    }
    if (sixByte) // not an else because in the above if, we can retry the command as 6 byte if it doesn't work.
    {
        if (SUCCESS ==
            scsi_Mode_Sense_6(
                device, modePage, C_CAST(uint8_t, modeLength), subpage, false, mpc,
                modeBuffer)) // don't disable block descriptors here since this is mostly to support old drives.
        {
            secureFileInfo* fpmp       = M_NULLPTR;
            bool            fileOpened = false;
            ret                        = SUCCESS;
            if (used6ByteCmd)
            {
                *used6ByteCmd = true;
            }
            if (modePage == MP_RETURN_ALL_PAGES || subpage == MP_SP_ALL_SUBPAGES)
            {
                // TODO: Consider a different validation routine...loop through the buffer and validate multiple pages
                // were found?
            }
            else
            {
                // validate the correct page was returned!
                uint8_t modeDataLen  = UINT8_C(0);
                uint8_t blockDescLen = UINT8_C(0);
                get_mode_param_header_6_fields(modeBuffer, modeLength, &modeDataLen, M_NULLPTR, M_NULLPTR,
                                               &blockDescLen);
                if (modeDataLen > 0 &&
                    modePage == get_bit_range_uint8(modeBuffer[MODE_PARAMETER_HEADER_6_LEN + blockDescLen], 5, 0))
                {
                    if (subpage > 0)
                    {
                        // validate we received a subpage correctly
                        if (modeBuffer[MODE_PARAMETER_HEADER_10_LEN + blockDescLen] & BIT6)
                        {
                            if (subpage != modeBuffer[MODE_PARAMETER_HEADER_10_LEN + blockDescLen + 1])
                            {
                                // subpage value does not match the request
                                ret = FAILURE;
                            }
                        }
                        else
                        {
                            ret = FAILURE;
                        }
                    }
                }
                else
                {
                    // page code already does not match!
                    // consider this a failure!
                    ret = FAILURE;
                }
            }
            if (!toBuffer && !fileOpened && ret != FAILURE)
            {
                if (SUCCESS == create_And_Open_Secure_Log_File_Dev_EZ(device, &fpmp, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, logName, fileExtension))
                {
                    fileOpened = true;
                }
                else
                {
                    if (fpmp != M_NULLPTR && fpmp->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ret;
                }
            }
            if (fileOpened && ret != FAILURE)
            {
                // write the vpd page to a file
                if (SEC_FILE_SUCCESS !=
                    secure_Write_File(fpmp, modeBuffer, modeLength, sizeof(uint8_t), modeLength, M_NULLPTR))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        perror("Error writing vpd data to a file!\n");
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                    {
                        print_str("Error closing file!\n");
                    }
                    fileOpened = false;
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ERROR_WRITING_FILE;
                }
            }
            if (toBuffer && ret != FAILURE)
            {
                if (0 != safe_memcpy(myBuf, bufSize, modeBuffer, modeLength))
                {
                    return BAD_PARAMETER;
                }
            }
            if (fileOpened)
            {
                if (SEC_FILE_SUCCESS != secure_Flush_File(fpmp))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        perror("Error flushing data!\n");
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                    {
                        print_str("Error closing file!\n");
                    }
                    fileOpened = false;
                    safe_free_aligned(&modeBuffer);
                    free_Secure_File_Info(&fpmp);
                    return ERROR_WRITING_FILE;
                }
                if (SEC_FILE_SUCCESS != secure_Close_File(fpmp))
                {
                    print_str("Error closing file!\n");
                }
                fileOpened = false;
                free_Secure_File_Info(&fpmp);
            }
        }
        else
        {
            ret = FAILURE;
        }
    }
    // if we are here and this hack has not already been validated, then validate it to skip future retries.
    if (device->drive_info.passThroughHacks.scsiHacks.mp6sp0Success > 0 && retriedMP6 && ret == SUCCESS &&
        !is_Empty(modeBuffer, modeLength))
    {
        set_Hack_SCSI_Mode6B_For_Subpage_Zero(M_CONST_CAST(tDevice*, device), true, PH_BY_PROBE);
    }
    safe_free_aligned(&modeBuffer);
    return ret;
}

M_PARAM_WO_SIZE(1, 2)
static M_INLINE void modify_Short_Blk_Desc_Num_Blocks(uint8_t* M_NONNULL mp, uint8_t mpheaderlen, uint32_t lba)
{
    mp[mpheaderlen + 0] = M_Byte3(lba);
    mp[mpheaderlen + 1] = M_Byte2(lba);
    mp[mpheaderlen + 2] = M_Byte1(lba);
    mp[mpheaderlen + 3] = M_Byte0(lba);
}

M_PARAM_WO_SIZE(1, 2)
static M_INLINE void modify_Short_Blk_Desc_Block_Len(uint8_t* M_NONNULL mp, uint8_t mpheaderlen, uint32_t len)
{
    mp[mpheaderlen + 5] = M_Byte2(len);
    mp[mpheaderlen + 6] = M_Byte1(len);
    mp[mpheaderlen + 7] = M_Byte0(len);
}

M_PARAM_WO_SIZE(1, 2)
static M_INLINE void modify_Long_Blk_Desc_Num_Blocks(uint8_t* M_NONNULL mp, uint8_t mpheaderlen, uint64_t lba)
{
    mp[mpheaderlen + 0] = M_Byte7(lba);
    mp[mpheaderlen + 1] = M_Byte6(lba);
    mp[mpheaderlen + 2] = M_Byte5(lba);
    mp[mpheaderlen + 3] = M_Byte4(lba);
    mp[mpheaderlen + 4] = M_Byte3(lba);
    mp[mpheaderlen + 5] = M_Byte2(lba);
    mp[mpheaderlen + 6] = M_Byte1(lba);
    mp[mpheaderlen + 7] = M_Byte0(lba);
}

M_PARAM_WO_SIZE(1, 2)
static M_INLINE void modify_Long_Blk_Desc_Block_Len(uint8_t* M_NONNULL mp, uint8_t mpheaderlen, uint32_t len)
{
    mp[mpheaderlen + 12] = M_Byte3(len);
    mp[mpheaderlen + 13] = M_Byte2(len);
    mp[mpheaderlen + 14] = M_Byte1(len);
    mp[mpheaderlen + 15] = M_Byte0(len);
}

M_PARAM_RO(1)
M_PARAM_RW(3)
static eReturnValues modify_SCSI_Block_Descriptor_10B(const tDevice* M_NONNULL            device,
                                                      modifyScsiBlkDescFields             modifications,
                                                      modifyScsiBlkDescFields* M_NULLABLE endingBlockDescriptor)
{
    eReturnValues ret = SUCCESS;
    // SPC2 added concept of long LBA, so use that to determine when to request long lba info.
    // NOTE: SBC allows returning 0 when requesting longlba format data, so need to check that as well if long lba is
    // not supported-TJE
    bool    llbaa        = M_ToBool(device->drive_info.scsiVersion >= SCSI_VERSION_SPC_2);
    uint8_t attemptCount = UINT8_C(
        0); // to prevent weird case of misbehaving hardware that fails to respond correctly with and without llbaa
    // Use a do-while here. If reaching the end and llbaa is false, exit the loop.
    // this will allow for a retry when needed or only run the command once if llbaa is not supported on older products
    do
    {
        uint8_t  mpalloclen = MODE_PARAMETER_HEADER_10_LEN + LONG_LBA_BLOCK_DESCRIPTOR_LEN;
        uint8_t* mp         = M_STATIC_CAST(
            uint8_t*, safe_calloc_aligned(mpalloclen, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        if (mp == M_NULLPTR)
        {
            return MEMORY_FAILURE;
        }
        ++attemptCount;
        if (SUCCESS == scsi_Mode_Sense_10(device, 0, mpalloclen, 0, false, llbaa, MPC_CURRENT_VALUES, mp))
        {
            uint16_t modeDataLen   = UINT16_C(0);
            uint16_t blockDescLen  = UINT16_C(0);
            bool     returnedllbaa = false;
            get_mode_param_header_10_fields(mp, mpalloclen, &modeDataLen, M_NULLPTR, M_NULLPTR, &returnedllbaa,
                                            &blockDescLen);
            if (blockDescLen > 0)
            {
                uint64_t startLBAToVerify    = UINT64_C(0);
                uint64_t startBlkLenToVerify = UINT64_C(0);
                if (llbaa != returnedllbaa)
                {
                    print_str("WARNING: Requested long lba mode and returned mode header data do not match!\n");
                }
                if (returnedllbaa)
                {
                    // long block descriptor
                    // TODO: check this matches the requested llbaa value?
                    get_mode_long_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_10_LEN, blockDescLen,
                                                          &startLBAToVerify, &startBlkLenToVerify);
                    if (startLBAToVerify == UINT64_C(0))
                    {
                        // longlba mode returned without error, but need to use short block descriptor instead since
                        // this is zero
                        llbaa = false;
                        safe_free_aligned(&mp);
                        continue;
                    }
                    // Modify requested fields
                    if (modifications.modifyNumBlocks)
                    {
                        modify_Long_Blk_Desc_Num_Blocks(mp, MODE_PARAMETER_HEADER_10_LEN,
                                                        modifications.numberOfLogicalBlocks);
                    }
                    if (modifications.modifyBlockLen)
                    {
                        modify_Long_Blk_Desc_Block_Len(mp, MODE_PARAMETER_HEADER_10_LEN,
                                                       modifications.logicalBlockLength);
                    }
                }
                else
                {
                    // short block descriptor
                    uint32_t startingNumBlocks = UINT32_C(0);
                    uint32_t startingBlkLen    = UINT32_C(0);
                    get_mode_short_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_10_LEN, blockDescLen,
                                                           &startingNumBlocks, &startingNumBlocks);
                    startLBAToVerify    = startingNumBlocks;
                    startBlkLenToVerify = startingBlkLen;
                    if (llbaa == false && startingNumBlocks == UINT32_MAX)
                    {
                        // retry with long LBA mode since this appears to be a larger drive than can be represented by
                        // 32bit LBA
                        llbaa = true;
                        safe_free_aligned(&mp);
                        continue;
                    }
                    // TODO: density code for non-SBC/ZBC devices and smaller number of blocks field for non-SBC/ZBC
                    if (modifications.modifyNumBlocks)
                    {
                        modify_Short_Blk_Desc_Num_Blocks(mp, MODE_PARAMETER_HEADER_10_LEN,
                                                         get_DWord0(modifications.numberOfLogicalBlocks));
                    }
                    if (modifications.modifyBlockLen)
                    {
                        modify_Short_Blk_Desc_Block_Len(mp, MODE_PARAMETER_HEADER_10_LEN,
                                                        modifications.logicalBlockLength);
                    }
                }
                // clear out mode page length
                mp[MODE_HEADER_10_MP_LEN_OFFSET + 0] = RESERVED;
                mp[MODE_HEADER_10_MP_LEN_OFFSET + 1] = RESERVED;
                mp[MODE_HEADER_10_DEV_SPECIFIC]      = modifications.deviceSpecific;
                // if we made it to here, the returned block descriptor has been modified and is ready to send back to
                // the device
                if (SUCCESS == scsi_Mode_Select_10(device, mpalloclen, false, false, false, mp, mpalloclen))
                {
                    // accepted without error, so check if it changed based on the request or not
                    if (SUCCESS == scsi_Mode_Sense_10(device, 0, mpalloclen, 0, false, llbaa, MPC_CURRENT_VALUES, mp))
                    {
                        get_mode_param_header_10_fields(mp, mpalloclen, &modeDataLen, M_NULLPTR, M_NULLPTR,
                                                        &returnedllbaa, &blockDescLen);
                        if (blockDescLen > 0)
                        {
                            uint64_t endingLBAToVerify    = UINT64_C(0);
                            uint64_t endingBlkLenToVerify = UINT64_C(0);
                            if (returnedllbaa)
                            {
                                get_mode_long_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_10_LEN, blockDescLen,
                                                                      &endingLBAToVerify, &endingBlkLenToVerify);
                            }
                            else
                            {
                                // short block descriptor
                                uint32_t endingNumBlocks = UINT32_C(0);
                                uint32_t endingBlkLen    = UINT32_C(0);
                                get_mode_short_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_10_LEN, blockDescLen,
                                                                       &endingNumBlocks, &endingBlkLen);
                                endingLBAToVerify    = endingNumBlocks;
                                endingBlkLenToVerify = endingBlkLen;
                            }
                            if (endingBlockDescriptor != M_NULLPTR)
                            {
                                endingBlockDescriptor->numberOfLogicalBlocks = endingLBAToVerify;
                                endingBlockDescriptor->logicalBlockLength =
                                    M_STATIC_CAST(uint32_t, endingBlkLenToVerify);
                            }
                            // verify changes happened
                            if (modifications.modifyNumBlocks)
                            {
                                if (modifications.numberOfLogicalBlocks == UINT64_MAX)
                                {
                                    if (!modifications.modifyBlockLen && startLBAToVerify == endingLBAToVerify &&
                                        endingLBAToVerify != (return_Device_MaxLba(device) + UINT64_C(1)))
                                    {
                                        ret = NOT_SUPPORTED;
                                    }
                                }
                                else if (endingLBAToVerify != modifications.numberOfLogicalBlocks)
                                {
                                    ret = NOT_SUPPORTED;
                                }
                            }
                            if (modifications.modifyBlockLen)
                            {
                                if (endingBlkLenToVerify != modifications.logicalBlockLength &&
                                    endingBlkLenToVerify != startBlkLenToVerify)
                                {
                                    ret = NOT_SUPPORTED;
                                }
                            }
                            // if we make it to here we have completed the change and done the verification, so exit the
                            // loop
                            break;
                        }
                        else
                        {
                            ret = FAILURE;
                        }
                    }
                    else
                    {
                        ret = COMMAND_FAILURE;
                    }
                }
                else
                {
                    ret = COMMAND_FAILURE;
                }
            }
            else
            {
                ret = NOT_SUPPORTED;
            }
        }
        else
        {
            ret = COMMAND_FAILURE;
        }
        safe_free_aligned(&mp);
    } while (llbaa == true && ret == SUCCESS && attemptCount <= 2);
    if (attemptCount > 2)
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(3)
static eReturnValues modify_SCSI_Block_Descriptor_6B(const tDevice* M_NONNULL            device,
                                                     modifyScsiBlkDescFields             modifications,
                                                     modifyScsiBlkDescFields* M_NULLABLE endingBlockDescriptor)
{
    eReturnValues ret        = SUCCESS;
    uint8_t       mpalloclen = MODE_PARAMETER_HEADER_6_LEN + SHORT_LBA_BLOCK_DESCRIPTOR_LEN;
    uint8_t*      mp         = M_STATIC_CAST(
        uint8_t*, safe_calloc_aligned(mpalloclen, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (mp == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    if (SUCCESS == scsi_Mode_Sense_6(device, 0, mpalloclen, 0, false, MPC_CURRENT_VALUES, mp))
    {
        uint8_t modeDataLen  = UINT8_C(0);
        uint8_t blockDescLen = UINT8_C(0);
        get_mode_param_header_6_fields(mp, mpalloclen, &modeDataLen, M_NULLPTR, M_NULLPTR, &blockDescLen);
        if (blockDescLen > 0)
        {
            uint32_t startingNumBlocks = UINT32_C(0);
            uint32_t startingBlkLen    = UINT32_C(0);
            get_mode_short_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_6_LEN, blockDescLen, &startingNumBlocks,
                                                   &startingNumBlocks);
            // TODO: density code for non-SBC/ZBC devices and smaller number of blocks field for non-SBC/ZBC
            if (modifications.modifyNumBlocks)
            {
                modify_Short_Blk_Desc_Num_Blocks(mp, MODE_PARAMETER_HEADER_6_LEN,
                                                 get_DWord0(modifications.numberOfLogicalBlocks));
            }
            if (modifications.modifyBlockLen)
            {
                modify_Short_Blk_Desc_Block_Len(mp, MODE_PARAMETER_HEADER_6_LEN, modifications.logicalBlockLength);
            }
            // mode data length field is reserved during mode select so zeroing it out
            mp[MODE_HEADER_6_MP_LEN_OFFSET] = RESERVED;
            mp[MODE_HEADER_6_DEV_SPECIFIC]  = modifications.deviceSpecific;
            if (SUCCESS == scsi_Mode_Select_6(device, mpalloclen, false, false, false, mp, mpalloclen))
            {
                // device did not complain. Verify it worked with a mode sense again and compare the fields
                if (SUCCESS == scsi_Mode_Sense_6(device, 0, mpalloclen, 0, false, MPC_CURRENT_VALUES, mp))
                {
                    modeDataLen  = UINT8_C(0);
                    blockDescLen = UINT8_C(0);
                    get_mode_param_header_6_fields(mp, mpalloclen, &modeDataLen, M_NULLPTR, M_NULLPTR, &blockDescLen);
                    if (blockDescLen > 0)
                    {
                        uint32_t endingNumBlocks = UINT32_C(0);
                        uint32_t endingBlkLen    = UINT32_C(0);
                        get_mode_short_block_descriptor_fields(mp + MODE_PARAMETER_HEADER_6_LEN, blockDescLen,
                                                               &endingNumBlocks, &endingBlkLen);
                        if (endingBlockDescriptor != M_NULLPTR)
                        {
                            endingBlockDescriptor->numberOfLogicalBlocks = endingNumBlocks;
                            endingBlockDescriptor->logicalBlockLength    = endingBlkLen;
                        }
                        if (modifications.modifyNumBlocks)
                        {
                            if (modifications.numberOfLogicalBlocks == UINT64_MAX)
                            {
                                if (!modifications.modifyBlockLen && startingNumBlocks == endingNumBlocks &&
                                    endingNumBlocks != (return_Device_MaxLba(device) + UINT64_C(1)))
                                {
                                    ret = NOT_SUPPORTED;
                                }
                            }
                            else if (endingNumBlocks != modifications.numberOfLogicalBlocks)
                            {
                                ret = NOT_SUPPORTED;
                            }
                        }
                        if (modifications.modifyBlockLen)
                        {
                            if (endingBlkLen != modifications.logicalBlockLength && endingBlkLen != startingBlkLen)
                            {
                                ret = NOT_SUPPORTED;
                            }
                        }
                    }
                    else
                    {
                        // something went really wrong if we did not get back a block descriptor this time
                        ret = FAILURE;
                    }
                }
                else
                {
                    ret = COMMAND_FAILURE;
                }
            }
            else
            {
                // NOT_SUPPORTED??? or check for time to retry 10B?
                ret = COMMAND_FAILURE;
            }
        }
        else
        {
            ret = NOT_SUPPORTED;
        }
    }
    else
    {
        // TODO: If invalid opcode, retry with 10B?
        ret = COMMAND_FAILURE;
    }
    safe_free_aligned(&mp);
    return ret;
}

// steps:
// 1: Read current block descriptor
// 2: Modify the requested fields
// 3: Write block descriptor back
// 4: verify block descriptor changed as expected
M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues
modify_SCSI_Block_Descriptor(const tDevice* M_NONNULL            device,
                             modifyScsiBlkDescFields             modifications,
                             modifyScsiBlkDescFields* M_NULLABLE endingBlockDescriptor)
{
    eReturnValues ret = SUCCESS;
    if (device->drive_info.passThroughHacks.scsiHacks.noModePages)
    {
        return NOT_SUPPORTED;
    }
    if (use_6B_SCSI_Mode(device, 0, 0))
    {
        ret = modify_SCSI_Block_Descriptor_6B(device, modifications, endingBlockDescriptor);
    }
    else
    {
        ret = modify_SCSI_Block_Descriptor_10B(device, modifications, endingBlockDescriptor);
    }
    return ret;
}

// TODO: Need to move this to a different location in opensea-transport instead of this layer.-TJE
M_PARAM_RO(1)
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API bool is_SCSI_Read_Buffer_16_Supported(const tDevice* M_NONNULL device)
{
    bool supported = false;
    if (device->drive_info.passThroughHacks.scsiHacks.readBufferCmdSize == INT8_C(0))
    {
        scsiOperationCodeInfoRequest readBuf16SupReq;
        M_INITIALIZE_STRUCTURE(&readBuf16SupReq, sizeof(scsiOperationCodeInfoRequest));
        readBuf16SupReq.operationCode      = READ_BUFFER_16_CMD;
        readBuf16SupReq.serviceActionValid = false;
        eSCSICmdSupport readBuf16Support   = is_SCSI_Operation_Code_Supported(device, &readBuf16SupReq);
        if (readBuf16Support == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
        {
            supported = true;
            set_Hack_SCSI_Read_Buffer_Cmd_Size(M_CONST_CAST(tDevice*, device), INT8_C(16), PH_BY_PROBE);
        }
        else
        {
            set_Hack_SCSI_Read_Buffer_Cmd_Size(M_CONST_CAST(tDevice*, device), INT8_C(10), PH_BY_PROBE);
        }
    }
    else if (device->drive_info.passThroughHacks.scsiHacks.readBufferCmdSize == INT8_C(16))
    {
        supported = true;
    }
    return supported;
}

//! \def SCSI_ERROR_HISTORY_DIRECTORY_LEN
//! \brief size used to read the error history directory (2088 bytes)
#define SCSI_ERROR_HISTORY_DIRECTORY_LEN 2088

M_PARAM_RO(1)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Error_History_Size(const tDevice* M_NONNULL device,
                                                                 uint8_t                  bufferID,
                                                                 uint32_t* M_NONNULL      errorHistorySize,
                                                                 bool                     createNewSnapshot,
                                                                 bool                     useReadBuffer16)
{
    eReturnValues ret = NOT_SUPPORTED;

    if (errorHistorySize == M_NULLPTR)
    {
        return BAD_PARAMETER;
    }

    uint8_t* errorHistoryDirectory =
        M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(SCSI_ERROR_HISTORY_DIRECTORY_LEN, sizeof(uint8_t),
                                                         get_Device_IO_Minimum_Alignment(device)));
    if (errorHistoryDirectory == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    uint8_t directoryID = UINT8_C(0);
    if (createNewSnapshot)
    {
        directoryID = 1;
    }
    bool gotData = false;
    if (useReadBuffer16)
    {
        if (SUCCESS == scsi_Read_Buffer_16(device, 0x1C, 0, directoryID, 0, SCSI_ERROR_HISTORY_DIRECTORY_LEN,
                                           errorHistoryDirectory))
        {
            gotData = true;
        }
    }
    else
    {
        if (SUCCESS ==
            scsi_Read_Buffer(device, 0x1C, directoryID, 0, SCSI_ERROR_HISTORY_DIRECTORY_LEN, errorHistoryDirectory))
        {
            gotData = true;
        }
    }
    if (gotData)
    {
        uint16_t directoryLength = M_BytesTo2ByteValue(errorHistoryDirectory[30], errorHistoryDirectory[31]);
#define SCSI_ERROR_HISTORY_DIRECTORY_DESC_START 32
        for (uint32_t directoryIter = SCSI_ERROR_HISTORY_DIRECTORY_DESC_START;
             (directoryIter + 8) <= C_CAST(uint32_t, directoryLength + SCSI_ERROR_HISTORY_DIRECTORY_DESC_START) &&
             (directoryIter + 8) <= SCSI_ERROR_HISTORY_DIRECTORY_LEN;
             directoryIter += 8)
        {
            if (errorHistoryDirectory[directoryIter + 0] == bufferID)
            {
                *errorHistorySize = M_BytesTo4ByteValue(
                    errorHistoryDirectory[directoryIter + 4], errorHistoryDirectory[directoryIter + 5],
                    errorHistoryDirectory[directoryIter + 6], errorHistoryDirectory[directoryIter + 7]);
                ret = SUCCESS;
                break;
            }
        }
    }
    safe_free_aligned(&errorHistoryDirectory);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
M_NULL_TERM_STRING(6)
M_PARAM_RO(6)
M_NONNULL_IF_NONZERO_PARAM(8, 9)
M_PARAM_WO_SIZE(8, 9)
M_NULL_TERM_STRING(10)
M_PARAM_RO(10)
M_PARAM_WO(12)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Error_History(const tDevice* M_NONNULL device,
                                                            uint8_t                  bufferID,
                                                            const char* M_NULLABLE   logName,
                                                            bool                     createNewSnapshot,
                                                            bool                     useReadBuffer16,
                                                            const char* M_NULLABLE   fileExtension,
                                                            bool                     toBuffer,
                                                            uint8_t* M_NULLABLE      myBuf,
                                                            uint32_t                 bufSize,
                                                            const char* M_NULLABLE   filePath,
                                                            uint32_t                 transferSizeBytes,
                                                            char* M_NULLABLE         fileNameUsed)
{
    eReturnValues   ret           = UNKNOWN;
    uint32_t        historyLen    = UINT32_C(0);
    secureFileInfo* fp_History    = M_NULLPTR;
    uint8_t*        historyBuffer = M_NULLPTR;

    ret = get_SCSI_Error_History_Size(device, bufferID, &historyLen, createNewSnapshot, useReadBuffer16);

    if (ret == SUCCESS)
    {
        // If the user wants it in a buffer...just return.
        if ((toBuffer) && (bufSize < historyLen))
        {
            return BAD_PARAMETER;
        }

        uint32_t increment = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_DEFAULT);
        if (transferSizeBytes != 0)
        {
            increment = transferSizeBytes; // use the user selected size (if it's non-zero)
        }
        if (increment > historyLen)
        {
            increment = historyLen;
        }
        if (!useReadBuffer16 && increment > UINT32_C(0xFFFFFF))
        {
            // TODO: This cap may violate the device's READ BUFFER offset boundary for the transfer and next offset.
            increment = UINT32_C(0xFFFFFF);
        }
        if (increment == 0)
        {
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Error: SCSI error history has no usable transfer size.\n");
            }
            return TRANSFER_SIZE_UNAVAILABLE;
        }
        historyBuffer = M_REINTERPRET_CAST(
            uint8_t*, safe_calloc_aligned(increment, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));

        if (historyBuffer == M_NULLPTR)
        {
            if (VERBOSITY_QUIET < device->deviceVerbosity)
            {
                perror("Calloc failure!\n");
            }
            return MEMORY_FAILURE;
        }

        bool     logFileOpened = false;
        uint64_t maxOffset     = UINT64_C(0xFFFFFF); // 24bits is maximum for standard readbuffer command
        if (useReadBuffer16)
        {
            maxOffset = UINT64_MAX;
        }
        uint64_t offset = UINT64_C(0);
        for (; offset < historyLen && offset <= maxOffset; offset += increment)
        {
            bool dataRetrieved = false;
            if ((offset + increment) > historyLen)
            {
                // adjusting the pull size so we don't accidentally get an error from a drive that doesn't want to
                // return more than the maximum it told is in this buffer ID.
                increment = C_CAST(uint32_t, historyLen - offset);
            }
            if (useReadBuffer16)
            {
                if (SUCCESS == scsi_Read_Buffer_16(device, SCSI_RB_ERROR_HISTORY, 0, bufferID, offset, increment, historyBuffer))
                {
                    dataRetrieved = true;
                }
            }
            else
            {
                if (SUCCESS ==
                    scsi_Read_Buffer(device, SCSI_RB_ERROR_HISTORY, bufferID, C_CAST(uint32_t, offset), increment, historyBuffer))
                {
                    dataRetrieved = true;
                }
            }
            if (dataRetrieved)
            {
                if (toBuffer)
                {
                    if (0 != safe_memcpy(&myBuf[offset], uint64_to_sizet(C_CAST(uint64_t, bufSize) - offset),
                                         historyBuffer, increment))
                    {
                        ret = BAD_PARAMETER;
                        break;
                    }
                }
                if (logName != M_NULLPTR &&
                    fileExtension != M_NULLPTR) // Because you can also get a log file & get it in buffer.
                {
                    if (!logFileOpened)
                    {
                        const eReturnValues openRet =
                            create_And_Open_Secure_Log_File_Dev_EZ(device, &fp_History,
                                                                   NAMING_SERIAL_NUMBER_DATE_TIME, filePath,
                                                                   logName, fileExtension);
                        if (openRet == SUCCESS && fp_History != M_NULLPTR)
                        {
                            logFileOpened = true;
                            if (fileNameUsed != M_NULLPTR)
                            {
                                if (0 != safe_memcpy(fileNameUsed, OPENSEA_PATH_MAX, fp_History->fullpath,
                                                     safe_strnlen(fp_History->fullpath, OPENSEA_PATH_MAX)))
                                {
                                    perror("Error copying file name used to output pointer");
                                    safe_free_aligned(&historyBuffer);
                                    free_Secure_File_Info(&fp_History);
                                    return MEMORY_FAILURE;
                                }
                            }
                        }
                        else
                        {
                            if (openRet == INSECURE_PATH)
                            {
                                ret = INSECURE_PATH;
                            }
                            else if (openRet == MEMORY_FAILURE)
                            {
                                ret = MEMORY_FAILURE;
                            }
                            else
                            {
                                ret = FILE_OPEN_ERROR;
                            }
                            safe_free_aligned(&historyBuffer);
                            free_Secure_File_Info(&fp_History);
                            break;
                        }
                    }
                    if (logFileOpened)
                    {
                        // write the history data to a file
                        if (SEC_FILE_SUCCESS != secure_Write_File(fp_History, historyBuffer, increment, sizeof(uint8_t),
                                                                  increment, M_NULLPTR))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error writing the history data to a file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_History))
                            {
                                print_str("Error closing file!\n");
                            }
                            logFileOpened = false;

                            safe_free_aligned(&historyBuffer);
                            free_Secure_File_Info(&fp_History);
                            return ERROR_WRITING_FILE;
                        }
                    }
                }
            }
            else
            {
                ret = FAILURE;
                break;
            }
        }
        if (ret == SUCCESS && offset < historyLen)
        {
            ret = TRUNCATED_FILE;
        }
        if (logFileOpened && fp_History)
        {
            if (SEC_FILE_SUCCESS != secure_Flush_File(fp_History))
            {
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    perror("Error flushing data!\n");
                }
                if (SEC_FILE_SUCCESS != secure_Close_File(fp_History))
                {
                    print_str("Error closing file!\n");
                }
                logFileOpened = false;
                safe_free_aligned(&historyBuffer);
                free_Secure_File_Info(&fp_History);
                return ERROR_WRITING_FILE;
            }
            if (SEC_FILE_SUCCESS != secure_Close_File(fp_History))
            {
                print_str("Error closing file!\n");
            }
        }
        safe_free_aligned(&historyBuffer);
    }
    free_Secure_File_Info(&fp_History);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_SMART_Extended_Comprehensive_Error_Log(const tDevice* M_NONNULL device,
                                                                                const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        return get_ATA_Log(device, ATA_LOG_EXTENDED_COMPREHENSIVE_SMART_ERROR_LOG, "SMART_Ext_Comp_Error_Log", "bin",
                           true, false, false, M_NULLPTR, 0, filePath, 0, 0);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
OPENSEA_OPERATIONS_API eReturnValues get_ATA_DST_Log(const tDevice* M_NONNULL device,
                                                     bool                     extLog,
                                                     const char* M_NULLABLE   filePath)
{
    if (extLog)
    {
        // read from GPL
        return get_ATA_Log(device, ATA_LOG_EXTENDED_SMART_SELF_TEST_LOG, "Ext_SMART_Self_Test_Results", "bin", true,
                           false, false, M_NULLPTR, 0, filePath, 0, 0);
    }
    else
    {
        // read from SMART
        return get_ATA_Log(device, ATA_LOG_SMART_SELF_TEST_LOG, "SMART_Self_Test_Results", "bin", false, true, false,
                           M_NULLPTR, 0, filePath, 0, 0);
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_DST_Log(const tDevice* M_NONNULL device, const char* M_NULLABLE filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        return get_ATA_DST_Log(device, device->drive_info.ata_Options.generalPurposeLoggingSupported, filePath);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        return get_SCSI_Log(device, LP_SELF_TEST_RESULTS, 0, "Self_Test_Results", "bin", false, M_NULLPTR, 0, filePath);
    }
    else if (get_Device_DriveType(device) == NVME_DRIVE)
    {
        return pull_Supported_NVMe_Logs(device, 6, PULL_LOG_BIN_FILE_MODE, 0);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_Pending_Defect_List(const tDevice* M_NONNULL device,
                                                             const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        // new is ACS4. Can be read with standard read log command if the drive supports the log.
        return get_ATA_Log(device, ATA_LOG_PENDING_DEFECTS_LOG, "Pending_Defects", "plst", true, false, false,
                           M_NULLPTR, 0, filePath, 0, 0);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        // this is new in SBC4. We can read this with a logsense command. (if the drive supports it)
        return get_SCSI_Log(device, LP_PENDING_DEFECTS, 0x01, "Pending_Defects", "plst", false, M_NULLPTR, 0, filePath);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_Identify_Device_Data_Log(const tDevice* M_NONNULL device,
                                                                  const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        return get_ATA_Log(device, ATA_LOG_IDENTIFY_DEVICE_DATA, "Identify_Device_Data_Log", "bin", true, true, false,
                           M_NULLPTR, 0, filePath, 0, 0);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_SATA_Phy_Event_Counters_Log(const tDevice* M_NONNULL device,
                                                                     const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        return get_ATA_Log(device, ATA_LOG_SATA_PHY_EVENT_COUNTERS_LOG, "SATA_Phy_Event_Counters", "bin", true, false,
                           false, M_NULLPTR, 0, filePath, 0, 0);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_Device_Statistics_Log(const tDevice* M_NONNULL device,
                                                               const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        return get_ATA_Log(device, ATA_LOG_DEVICE_STATISTICS, "Device_Statistics", "bin", true, true, false, M_NULLPTR,
                           0, filePath, 0, 0);
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        return get_SCSI_Log(device, LP_GENERAL_STATISTICS_AND_PERFORMANCE, 0, "Device_Statistics", "bin", false,
                            M_NULLPTR, 0, filePath);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

// PowerCondition log
M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues get_EPC_log(const tDevice* M_NONNULL device, const char* M_NULLABLE filePath)
{
    eReturnValues ret = FAILURE;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        // old code was reading address 0x12, however the ACS3 spec says 0x12 is the NCQ Queue Management log and 0x08
        // is the Power Conditions log
        ret =
            get_ATA_Log(device, ATA_LOG_POWER_CONDITIONS, "EPC", "EPC", true, false, false, M_NULLPTR, 0, filePath,
                        LEGACY_DRIVE_SEC_SIZE * 2, 0); // sending in an override to read both pages in one command - TJE
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        ret = get_SCSI_VPD(device, POWER_CONDITION, "EPC", "EPC", false, M_NULLPTR, 0, filePath);
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_DEPRECATED_REASON("Use pull_SCSI_Defect_List() instead to handle both Grown and Primary defect lists and select "
                    "a different address descriptor type")
M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues pull_SCSI_G_List(const tDevice* M_NONNULL device, const char* M_NULLABLE filePath)
{
    return pull_SCSI_Defect_List(device, AD_LONG_BLOCK_FORMAT_ADDRESS_DESCRIPTOR, true, false, filePath);
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
OPENSEA_OPERATIONS_API eReturnValues pull_SCSI_Defect_List(const tDevice* M_NONNULL device,
                                                           eSCSIAddressDescriptors  format,
                                                           bool                     primaryList,
                                                           bool                     grownList,
                                                           const char* M_NULLABLE   filePath)
{
    eReturnValues         ret = SUCCESS;
    scsiDefectList2Params defectList2Params;
    M_INITIALIZE_STRUCTURE(&defectList2Params, sizeof(scsiDefectList2Params));
    defectList2Params.sizeOfStruct     = sizeof(scsiDefectList2Params);
    defectList2Params.version          = SCSI_DEFECT_LIST_2_VERSION;
    defectList2Params.device           = device;
    defectList2Params.defectListFormat = format;
    defectList2Params.grownList        = grownList;
    defectList2Params.primaryList      = primaryList;
    defectList2Params.defects          = M_NULLPTR;
    defectList2Params.saveToFile       = true;
    defectList2Params.fileOpened       = false;
    defectList2Params.filePath         = filePath;
    defectList2Params.defectListFile   = M_NULLPTR;
    ret                                = get_SCSI_Defect_List_2(&defectList2Params);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues pull_SCSI_Informational_Exceptions_Log(const tDevice* M_NONNULL device,
                                                                            const char* M_NULLABLE   filePath)
{
    if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        return get_SCSI_Log(device, LP_INFORMATION_EXCEPTIONS, 0, "Informational_Exceptions", "bin", false, M_NULLPTR,
                            0, filePath);
    }
    else
    {
        return NOT_SUPPORTED;
    }
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
M_NONNULL_IF_NONZERO_PARAM(8, 9)
M_PARAM_WO_SIZE(8, 9)
M_NULL_TERM_STRING(10)
M_PARAM_RO(10)
OPENSEA_OPERATIONS_API eReturnValues get_ATA_Log(const tDevice* M_NONNULL device,
                                                 uint8_t                  logAddress,
                                                 const char* M_NULLABLE   logName,
                                                 const char* M_NULLABLE   fileExtension,
                                                 bool                     GPL,
                                                 bool                     SMART,
                                                 bool                     toBuffer,
                                                 uint8_t* M_NULLABLE      myBuf,
                                                 uint32_t                 bufSize,
                                                 const char* M_NULLABLE   filePath,
                                                 uint32_t                 transferSizeBytes,
                                                 uint16_t                 featureRegister)
{
    eReturnValues ret     = UNKNOWN;
    uint32_t      logSize = UINT32_C(0);

#ifdef _DEBUG
    printf("%s: -->\n", __FUNCTION__);
#endif

    if (transferSizeBytes % ATA_LOG_PAGE_LEN_BYTES)
    {
        return BAD_PARAMETER;
    }

    if ((logAddress == ATA_SCT_COMMAND_STATUS || logAddress == ATA_SCT_DATA_TRANSFER) &&
        device->drive_info.passThroughHacks.ataPTHacks.smartCommandTransportWithSMARTLogCommandsOnly)
    {
        GPL = false;
    }

    if (toBuffer)
    {
        ret     = SUCCESS;
        logSize = bufSize;
        if (bufSize % ATA_LOG_PAGE_LEN_BYTES)
        {
            return BAD_PARAMETER;
        }
    }
    else
    {
        ret = get_ATA_Log_Size(device, logAddress, &logSize, GPL, SMART);
    }
    if (ret == SUCCESS)
    {
        bool            logFromGPL = false;
        bool            fileOpened = false;
        secureFileInfo* fp_log     = M_NULLPTR;
        uint8_t*        logBuffer  = M_REINTERPRET_CAST(
            uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        if (logBuffer == M_NULLPTR)
        {
            perror("Calloc Failure!\n");
            return MEMORY_FAILURE;
        }

        if (GPL)
        {
            // read each log in chunks since some logs can get to be so large some controllers won't let you pull it all at once.
            uint32_t logXferSizeBytes = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE);
            // discovery can report 0 or below the minimum log page size; fall back to a single page
            // transfer so the pull still works rather than aborting
            if (logXferSizeBytes < ATA_LOG_PAGE_LEN_BYTES)
            {
                logXferSizeBytes = ATA_LOG_PAGE_LEN_BYTES;
            }
            if (transferSizeBytes > UINT32_C(0))
            {
                logXferSizeBytes = transferSizeBytes;
            }
            uint16_t pagesToReadAtATime =
                C_CAST(uint16_t, M_Min(logXferSizeBytes / ATA_LOG_PAGE_LEN_BYTES, UINT16_MAX));
            uint16_t numberOfLogPages = C_CAST(uint16_t, logSize / ATA_LOG_PAGE_LEN_BYTES);
            uint16_t pagesToReadNow   = UINT16_C(1);
            uint16_t currentPage      = UINT16_C(0);
            if (pagesToReadAtATime == 0)
            {
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    print_str("The requested transfer size is below the 512B minimum log page size!\n");
                }
                safe_free_aligned(&logBuffer);
                return BAD_PARAMETER;
            }
            logFromGPL = true;
            // Advance by the actual chunk, which is capped at the remaining pages.
            for (currentPage = UINT16_C(0); currentPage < numberOfLogPages; currentPage += pagesToReadNow)
            {
                ret            = SUCCESS; // assume success
                pagesToReadNow = C_CAST(uint16_t, M_Min(numberOfLogPages - currentPage, pagesToReadAtATime));
                if (currentPage > UINT16_C(0) &&
                    (logAddress == ATA_LOG_IDENTIFY_DEVICE_DATA || logAddress == ATA_LOG_DEVICE_STATISTICS))
                {
                    // special case to allow skipping reading unavailable pages. Need to have already read page 0
                    // Both of these logs use the same structure in the first 512B to indicate a list of supported
                    // pages. If reading either of these logs, we can skip a drive request when the page will come back
                    // as zeroes anyways This can be especially helpful for USB devices reading single sectors at a time
                    // on logs like device statistics.
                    bool skipAhead    = true;
                    bool doneChecking = false;
                    for (uint8_t pageIter = UINT8_C(0);
                         !doneChecking && pageIter < logBuffer[ATA_DEV_STATS_SUP_PG_LIST_LEN_OFFSET]; ++pageIter)
                    {
                        // offset = deviceStatsLog[ATA_DEV_STATS_SUP_PG_LIST_OFFSET + pageIter] * LEGACY_DRIVE_SEC_SIZE;
                        // check if the current page is in the list PLUS additional transfer length if reading more than
                        // a single page at a time!
                        for (uint32_t pageCheck = currentPage;
                             !doneChecking && pageCheck < C_CAST(uint32_t, (currentPage + pagesToReadAtATime));
                             pageCheck += UINT32_C(1))
                        {
                            if (pageCheck == logBuffer[ATA_DEV_STATS_SUP_PG_LIST_OFFSET + pageIter])
                            {
                                skipAhead    = false;
                                doneChecking = true;
                            }
                        }
                    }
                    if (skipAhead)
                    {
                        if (fileOpened)
                        {
                            // write out to a file
                            if (SEC_FILE_SUCCESS !=
                                secure_Write_File(
                                    fp_log, &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                    uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                    uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE, M_NULLPTR))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error writing a file!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                                {
                                    print_str("Error closing file!\n");
                                }
                                fileOpened = false;
                                safe_free_aligned(&logBuffer);
                                free_Secure_File_Info(&fp_log);
                                return ERROR_WRITING_FILE;
                            }
                            ret = SUCCESS;
                        }
                        if (toBuffer)
                        {
                            if (bufSize >= logSize)
                            {
                                if (0 != safe_memset(&myBuf[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                                     bufSize - (uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE),
                                                     0, uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE))
                                {
                                    safe_free_aligned(&logBuffer);
                                    return MEMORY_FAILURE;
                                }
                            }
                            else
                            {
                                return BAD_PARAMETER;
                            }
                        }
                        continue;
                    }
                }
                // loop and read each page or set of pages, then save to a file
                ret = send_ATA_Read_Log_Ext_Cmd(device, logAddress, currentPage,
                                                &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                                pagesToReadNow * LEGACY_DRIVE_SEC_SIZE, featureRegister);
                if (ret == SUCCESS)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        if (currentPage % UINT16_C(20) == UINT16_C(0))
                        {
                            if (!toBuffer)
                            {
                                print_str(".");
                                flush_stdout();
                            }
                        }
                    }
                    if (!toBuffer && !fileOpened)
                    {
                        if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(device, &fp_log,
                                                                              NAMING_SERIAL_NUMBER_DATE_TIME, filePath,
                                                                              logName, fileExtension))
                        {
                            fileOpened = true;
                        }
                        else
                        {
                            if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                            {
                                ret = INSECURE_PATH;
                            }
                            else
                            {
                                ret = FILE_OPEN_ERROR;
                            }
                            safe_free_aligned(&logBuffer);
                            free_Secure_File_Info(&fp_log);
                            return ret;
                        }
                    }
                    if (fileOpened)
                    {
                        // write out to a file
                        if (SEC_FILE_SUCCESS !=
                            secure_Write_File(fp_log, &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                              uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                              uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE, M_NULLPTR))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error writing a file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }
                            fileOpened = false;
                            safe_free_aligned(&logBuffer);
                            free_Secure_File_Info(&fp_log);
                            return ERROR_WRITING_FILE;
                        }
                        ret = SUCCESS;
                    }
                    if (toBuffer)
                    {
                        if (0 != safe_memcpy(&myBuf[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                             bufSize - uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE,
                                             &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                             uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE))
                        {
                            return BAD_PARAMETER;
                        }
                    }
                }
                else
                {
                    if (ret != NOT_SUPPORTED)
                    {
                        ret = FAILURE;
                    }
                    logSize    = UINT32_C(0);
                    logFromGPL = true;
                    break;
                }
            }
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                if (!toBuffer && fp_log)
                {
                    printf("\nBinary log saved to: %s\n", fp_log->fullpath);
                }
            }
        }
        // if the log wasn't found in the GPL directory, then try reading from the SMART directory
        if (!logFromGPL && SMART)
        {
            ret = UNKNOWN; // start fresh again...
            // read the log from SMART
            if (ata_SMART_Read_Log(device, logAddress, logBuffer, logSize) == 0)
            {
                if (!toBuffer && !fileOpened)
                {
                    if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(device, &fp_log,
                                                                          NAMING_SERIAL_NUMBER_DATE_TIME, filePath,
                                                                          logName, fileExtension))
                    {
                        fileOpened = true;
                    }
                    else
                    {
                        if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                        {
                            ret = INSECURE_PATH;
                        }
                        else
                        {
                            ret = FILE_OPEN_ERROR;
                        }
                        safe_free_aligned(&logBuffer);
                        free_Secure_File_Info(&fp_log);
                        return ret;
                    }
                }
                if (fileOpened)
                {
                    // write out to a file
                    if (SEC_FILE_SUCCESS !=
                        secure_Write_File(fp_log, logBuffer, logSize, sizeof(uint8_t), logSize, M_NULLPTR))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error writing a file!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }
                        fileOpened = false;
                        safe_free_aligned(&logBuffer);
                        free_Secure_File_Info(&fp_log);
                        return ERROR_WRITING_FILE;
                    }
                    ret = SUCCESS;
                }
                if (toBuffer)
                {
                    if (0 != safe_memcpy(myBuf, bufSize, logBuffer, logSize))
                    {
                        return BAD_PARAMETER;
                    }
                }
                else
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str("\n");
                        printf("Binary log saved to: %s\n", fp_log->fullpath);
                    }
                }
            }
            else
            {
                // failed to read the log...
                ret = FAILURE;
            }
        }

        if (fileOpened)
        {
            if (SEC_FILE_SUCCESS != secure_Flush_File(fp_log))
            {
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    perror("Error flushing data!\n");
                }
                if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                {
                    print_str("Error closing file!\n");
                }
                fileOpened = false;
                safe_free_aligned(&logBuffer);
                free_Secure_File_Info(&fp_log);
                return ERROR_WRITING_FILE;
            }
            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
            {
                print_str("Error closing file!\n");
            }
            fileOpened = false;
        }
        safe_free_aligned(&logBuffer);
        free_Secure_File_Info(&fp_log);
    }

#ifdef _DEBUG
    printf("%s: <--\n", __FUNCTION__);
#endif
    return ret;
}

//-----------------------------------------------------------------------------
//
//! get_SCSI_Log
//
//! \brief   generic function to pull an SCSI log and save it to a file
//
//  Entry:
//!   \param[in]  device - file descriptor
//!   \param[in]  logAddress - the address of the log you wish to pull
//!   \param[in]  subpage - set this to something other than zero if looking for a specific subpage to a log
//!   \param[in]  logName - a string that is the name of the log (NO SPACES please!) M_NULLPTR if no file output needed
//!   \param[in]  fileExtension - a string for the file extension. You do not need to include a dot character.
//!   \param[in]  toBuffer - boolean flag specifying if you want to return data in buffer
//!   \param[in]  myBuf - buffer to return data in if toBuffer is true
//!   \param[in]  bufSize - size of the buffer to get data filled into it (use get_SCSI_Log_Size)
//!   \param[in]  filePath - string with path to output the file to. Can be M_NULLPTR for current directory.
//!
//  Exit:
//!   \return SUCCESS = good, !SUCCESS something went wrong see error codes
//
//-----------------------------------------------------------------------------

M_PARAM_RO(1)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
M_NONNULL_IF_NONZERO_PARAM(7, 8)
M_PARAM_WO_SIZE(7, 8)
M_NULL_TERM_STRING(9)
M_PARAM_RO(9)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_Log(const tDevice* M_NONNULL device,
                                                  uint8_t                  logAddress,
                                                  uint8_t                  subpage,
                                                  const char* M_NULLABLE   logName,
                                                  const char* M_NULLABLE   fileExtension,
                                                  bool                     toBuffer,
                                                  uint8_t* M_NULLABLE      myBuf,
                                                  uint32_t                 bufSize,
                                                  const char* M_NULLABLE   filePath)
{
    eReturnValues   ret       = UNKNOWN;
    uint32_t        pageLen   = UINT32_C(0);
    secureFileInfo* fp_log    = M_NULLPTR;
    uint8_t*        logBuffer = M_NULLPTR;

    if (toBuffer)
    {
        ret     = SUCCESS;
        pageLen = bufSize;
    }
    else
    {
        ret = get_SCSI_Log_Size(device, logAddress, subpage, &pageLen);
    }
    if (ret == SUCCESS)
    {
        // If the user wants it in a buffer...just return.
        if (toBuffer && ((bufSize < pageLen) || myBuf == M_NULLPTR))
        {
            return BAD_PARAMETER;
        }
        else if (toBuffer)
        {
            logBuffer = myBuf;
        }
        else
        {
            logBuffer = M_REINTERPRET_CAST(
                uint8_t*, safe_calloc_aligned(pageLen, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        }
        if (logBuffer == M_NULLPTR)
        {
            if (VERBOSITY_QUIET < device->deviceVerbosity)
            {
                perror("Calloc failure!\n");
            }
            return MEMORY_FAILURE;
        }

        if (scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, logAddress, subpage, 0, logBuffer,
                               C_CAST(uint16_t, pageLen)) == SUCCESS)
        {
            uint32_t returnedPageLength =
                M_STATIC_CAST(uint32_t, M_BytesTo2ByteValue(logBuffer[2], logBuffer[3])) + LOG_PAGE_HEADER_LENGTH;
            ret = SUCCESS;
            if (!toBuffer && logName && fileExtension) // Because you can also get a log file & get it in buffer.
            {
                if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                   device, &fp_log, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, logName, fileExtension))
                {
                    // write the log to a file
                    if (SEC_FILE_SUCCESS != secure_Write_File(fp_log, logBuffer, pageLen, sizeof(uint8_t),
                                                              M_Min(pageLen, returnedPageLength), M_NULLPTR))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error writing to a file!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }
                        if (!toBuffer)
                        {
                            safe_free_aligned(&logBuffer);
                        }
                        free_Secure_File_Info(&fp_log);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Flush_File(fp_log))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }
                        if (!toBuffer)
                        {
                            safe_free_aligned(&logBuffer);
                        }
                        free_Secure_File_Info(&fp_log);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                    {
                        print_str("Error closing file!\n");
                    }
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str("\n");
                        printf("Binary log saved to: %s\n", fp_log->fullpath);
                    }
                }
                else
                {
                    if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FAILURE;
                    }
                    safe_free_aligned(&logBuffer);
                    free_Secure_File_Info(&fp_log);
                }
            }
        }
        else
        {
            if (is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
            {
                ret = NOT_SUPPORTED;
            }
            else
            {
                ret = FAILURE;
            }
        }
        if (!toBuffer)
        {
            safe_free_aligned(&logBuffer);
        }
        free_Secure_File_Info(&fp_log);
    }
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(3)
M_PARAM_RO(3)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
M_NONNULL_IF_NONZERO_PARAM(6, 7)
M_PARAM_WO_SIZE(6, 7)
M_NULL_TERM_STRING(8)
M_PARAM_RO(8)
OPENSEA_OPERATIONS_API eReturnValues get_SCSI_VPD(const tDevice* M_NONNULL device,
                                                  uint8_t                  pageCode,
                                                  const char* M_NULLABLE   logName,
                                                  const char* M_NULLABLE   fileExtension,
                                                  bool                     toBuffer,
                                                  uint8_t* M_NULLABLE      myBuf,
                                                  uint32_t                 bufSize,
                                                  const char* M_NULLABLE   filePath)
{
    eReturnValues ret             = UNKNOWN;
    uint32_t      vpdBufferLength = UINT32_C(0);
    if (toBuffer)
    {
        ret             = SUCCESS;
        vpdBufferLength = bufSize;
    }
    else
    {
        ret = get_SCSI_VPD_Page_Size(device, pageCode, &vpdBufferLength);
    }
    if (ret == SUCCESS)
    {
        secureFileInfo* fp_vpd    = M_NULLPTR;
        uint8_t*        vpdBuffer = M_REINTERPRET_CAST(
            uint8_t*, safe_calloc_aligned(vpdBufferLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        bool fileOpened = false;
        if (vpdBuffer == M_NULLPTR)
        {
            if (VERBOSITY_QUIET < device->deviceVerbosity)
            {
                perror("Calloc failure!\n");
            }
            return MEMORY_FAILURE;
        }
        // read the requested VPD page
        ret = scsi_Inquiry(device, vpdBuffer, vpdBufferLength, pageCode, true, false);
        if (ret == SUCCESS)
        {
            if (!toBuffer && !fileOpened && ret != FAILURE)
            {
                if (SUCCESS == create_And_Open_Secure_Log_File_Dev_EZ(device, &fp_vpd, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, logName, fileExtension))
                {
                    fileOpened = true;
                }
                else
                {
                    if (fp_vpd != M_NULLPTR && fp_vpd->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&vpdBuffer);
                    free_Secure_File_Info(&fp_vpd);
                }
            }
            if (fileOpened && ret != FAILURE)
            {
                // write the vpd page to a file
                if (SEC_FILE_SUCCESS !=
                    secure_Write_File(fp_vpd, vpdBuffer, vpdBufferLength, sizeof(uint8_t), vpdBufferLength, M_NULLPTR))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        perror("Error writing vpd page to a file!\n");
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fp_vpd))
                    {
                        print_str("Error closing file!\n");
                    }
                    fileOpened = false;
                    safe_free_aligned(&vpdBuffer);
                    free_Secure_File_Info(&fp_vpd);
                    return ERROR_WRITING_FILE;
                }
                if (device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str("\n");
                    printf("Binary log saved to: %s\n", fp_vpd->fullpath);
                }
            }
            if (toBuffer && ret != FAILURE)
            {
                if (0 != safe_memcpy(myBuf, bufSize, vpdBuffer, vpdBufferLength))
                {
                    return BAD_PARAMETER;
                }
            }
        }
        if (fileOpened)
        {
            if (SEC_FILE_SUCCESS != secure_Flush_File(fp_vpd))
            {
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    perror("Error flushing data!\n");
                }
                if (SEC_FILE_SUCCESS != secure_Close_File(fp_vpd))
                {
                    print_str("Error closing file!\n");
                }
                fileOpened = false;
                safe_free_aligned(&vpdBuffer);
                free_Secure_File_Info(&fp_vpd);
                return ERROR_WRITING_FILE;
            }
            if (SEC_FILE_SUCCESS != secure_Close_File(fp_vpd))
            {
                print_str("Error closing file!\n");
            }
            fileOpened = false;
        }
        safe_free_aligned(&vpdBuffer);
        free_Secure_File_Info(&fp_vpd);
    }
    return ret;
}

static uint32_t telemetry_Default_Transfer_Size(uint32_t discoveredSize)
{
    return M_Max(ATA_LOG_PAGE_LEN_BYTES, uint32_round_down_power2(discoveredSize, ATA_LOG_PAGE_LEN_BYTES));
}

M_PARAM_RO(1)
M_NONNULL_IF_NONZERO_PARAM(5, 6)
M_PARAM_WO_SIZE(5, 6)
M_NULL_TERM_STRING(7)
M_PARAM_RO(7)
static eReturnValues ata_Pull_Telemetry_Log(const tDevice* M_NONNULL device,
                                            bool                     currentOrSaved,
                                            uint8_t                  islDataSet,
                                            bool                     saveToFile,
                                            uint8_t* M_NULLABLE      ptrData,
                                            uint32_t                 dataSize,
                                            const char* M_NULLABLE   filePath,
                                            uint32_t                 transferSizeBytes)
{
    eReturnValues   ret = SUCCESS;
    secureFileInfo* isl = M_NULLPTR;
    if (transferSizeBytes % ATA_LOG_PAGE_LEN_BYTES)
    {
        return BAD_PARAMETER;
    }
    uint8_t* dataBuffer = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(ATA_LOG_PAGE_LEN_BYTES, sizeof(uint8_t),
                                                                           get_Device_IO_Minimum_Alignment(device)));
    if (dataBuffer == M_NULLPTR)
    {
        perror("calloc failure");
        return MEMORY_FAILURE;
    }
    // check the GPL directory to make sure that the internal status log is supported by the drive
    if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_DIRECTORY, 0, dataBuffer, ATA_LOG_PAGE_LEN_BYTES, 0))
    {
        uint8_t islLogToPull = UINT8_C(0);
        if (currentOrSaved == true)
        {
            // current
            islLogToPull = ATA_LOG_CURRENT_DEVICE_INTERNAL_STATUS_DATA_LOG;
        }
        else
        {
            // saved
            islLogToPull = ATA_LOG_SAVED_DEVICE_INTERNAL_STATUS_DATA_LOG;
        }
        if (get_ATA_Log_Size_From_Directory(dataBuffer, islLogToPull) > UINT32_C(0))
        {
            if (saveToFile)
            {
                if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                   device, &isl, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, "TELEMETRY", "bin"))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        printf("Saving telemetry log to file: %s\n", isl->fullpath);
                    }
                }
                else
                {
                    if (isl != M_NULLPTR && isl->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&dataBuffer);
                    free_Secure_File_Info(&isl);
                    return ret;
                }
            }
            // read the first sector of the log with the trigger bit set
            if (SUCCESS ==
                send_ATA_Read_Log_Ext_Cmd(device, islLogToPull, 0, dataBuffer, LEGACY_DRIVE_SEC_SIZE, UINT16_C(0x0001)))
            {
                // now we need to check the sizes reported for the log and what the user is requesting to pull (and save
                // what we just read to a file)
                uint16_t reportedSmallSize  = UINT16_C(0);
                uint16_t reportedMediumSize = UINT16_C(0);
                uint16_t reportedLargeSize  = UINT16_C(0);
                uint16_t islPullingSize     = UINT16_C(0);
                uint16_t pageNumber         = UINT16_C(0); // keep track of the current page we are reading/saving
                uint32_t pullChunkSize = telemetry_Default_Transfer_Size(
                    get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE));
                if (transferSizeBytes > UINT32_C(0))
                {
                    pullChunkSize = transferSizeBytes;
                }
                uint8_t* temp = M_NULLPTR;
                // saving first page to file
                if (saveToFile)
                {
                    if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                                              LEGACY_DRIVE_SEC_SIZE, M_NULLPTR))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error writing first page to a file!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        safe_free_aligned(&dataBuffer);
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        safe_free_aligned(&dataBuffer);
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                }
                else
                {
                    if (0 != safe_memcpy(ptrData, dataSize, dataBuffer, LEGACY_DRIVE_SEC_SIZE))
                    {
                        safe_free_aligned(&dataBuffer);
                        return BAD_PARAMETER;
                    }
                }
                // getting isl sizes (little endian)
                reportedSmallSize  = M_BytesTo2ByteValue(dataBuffer[9], dataBuffer[8]);
                reportedMediumSize = M_BytesTo2ByteValue(dataBuffer[11], dataBuffer[10]);
                reportedLargeSize  = M_BytesTo2ByteValue(dataBuffer[13], dataBuffer[12]);
                // check what the user requested us try and pull and set a size based off of what the drive reports
                // supporting (ex, if they asked for large, but only small is available, return the small information
                // set)
                if (islDataSet > TELEMETRY_LOG_LARGE_DATA_SET || islDataSet < TELEMETRY_LOG_MIN_DATA_SET)
                {
                    // Set to largest possible space by default that the ATA spec supports
                    islDataSet = TELEMETRY_LOG_LARGE_DATA_SET;
                }
                switch (islDataSet)
                {
                case TELEMETRY_LOG_LARGE_DATA_SET: // large
                    islPullingSize = reportedLargeSize;
                    if (islPullingSize > 0)
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_MEDIUM_DATA_SET: // medium
                    islPullingSize = reportedMediumSize;
                    if (islPullingSize > 0)
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_SMALL_DATA_SET: // small
                    islPullingSize = reportedSmallSize;
                    break;
                }
                // increment pageNumber to 1 and reallocate the local data buffer
                pageNumber += 1;
                temp = C_CAST(uint8_t*, safe_realloc_aligned(dataBuffer, 512, pullChunkSize,
                                                             get_Device_IO_Minimum_Alignment(device)));
                if (temp == M_NULLPTR)
                {
                    safe_free_aligned(&dataBuffer);
                    perror("realloc failure");
                    return MEMORY_FAILURE;
                }
                dataBuffer = temp;
                if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                {
                    safe_free_aligned(&dataBuffer);
                    perror("Error setting memory to zero for data buffer");
                    return MEMORY_FAILURE;
                }
                // read the remaining data
                for (pageNumber = UINT16_C(1); pageNumber < islPullingSize;
                     pageNumber += C_CAST(uint16_t, (pullChunkSize / LEGACY_DRIVE_SEC_SIZE)))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        if ((pageNumber - 1) % 16 == 0)
                        {
                            print_str(".");
                            flush_stdout();
                        }
                    }
                    // adjust pullcheck size so we don't try and request anything that's not supported by the drive
                    if (pageNumber + (pullChunkSize / LEGACY_DRIVE_SEC_SIZE) > islPullingSize)
                    {
                        pullChunkSize = C_CAST(uint32_t, (islPullingSize - pageNumber)) * LEGACY_DRIVE_SEC_SIZE;
                    }
                    // read each remaining chunk with the trigger bit set to 0
                    if (SUCCESS ==
                        send_ATA_Read_Log_Ext_Cmd(device, islLogToPull, pageNumber, dataBuffer, pullChunkSize, 0))
                    {
                        // save to file, or copy to the ptr we were given
                        if (saveToFile)
                        {
                            if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, pullChunkSize, sizeof(uint8_t),
                                                                      pullChunkSize, M_NULLPTR))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error writing to a file!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                free_Secure_File_Info(&isl);
                                return ERROR_WRITING_FILE;
                            }
                            if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error flushing data!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                free_Secure_File_Info(&isl);
                                return ERROR_WRITING_FILE;
                            }
                        }
                        else
                        {
                            if (0 != safe_memcpy(&ptrData[uint16_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE],
                                                 dataSize - (uint16_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE),
                                                 dataBuffer, uint32_to_sizet(pullChunkSize)))
                            {
                                safe_free_aligned(&dataBuffer);
                                return BAD_PARAMETER;
                            }
                        }
                    }
                    else
                    {
                        ret = FAILURE;
                        break;
                    }
                    if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                    {
                        safe_free_aligned(&dataBuffer);
                        perror("Error setting memory to zero for data buffer durring main loop pull");
                        return MEMORY_FAILURE;
                    }
                }
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    print_str("\n");
                }
                if (saveToFile)
                {
                    if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                    {
                        print_str("Error closing file!\n");
                    }
                }
            }
            else
            {
                ret = FAILURE;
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
    safe_free_aligned(&dataBuffer);
    free_Secure_File_Info(&isl);
    return ret;
}

M_PARAM_RO(1)
M_NONNULL_IF_NONZERO_PARAM(5, 6)
M_PARAM_WO_SIZE(5, 6)
M_NULL_TERM_STRING(7)
M_PARAM_RO(7)
static eReturnValues scsi_Pull_Telemetry_Log(const tDevice* M_NONNULL device,
                                             bool                     currentOrSaved,
                                             uint8_t                  islDataSet,
                                             bool                     saveToFile,
                                             uint8_t* M_NULLABLE      ptrData,
                                             uint32_t                 dataSize,
                                             const char* M_NULLABLE   filePath,
                                             uint32_t                 transferSizeBytes)
{
    eReturnValues   ret          = SUCCESS;
    secureFileInfo* isl          = M_NULLPTR;
    uint8_t islLogToPull = UINT8_C(0xFF);
    // Round up so an off-by-a-bit size never fails. LEGACY_DRIVE_SEC_SIZE must stay a power of two.
    if (transferSizeBytes)
    {
        if (transferSizeBytes > UINT32_MAX - (LEGACY_DRIVE_SEC_SIZE - 1))
        {
            return BAD_PARAMETER;
        }
        transferSizeBytes = unsigned_int_round_up_power2(transferSizeBytes, LEGACY_DRIVE_SEC_SIZE);
    }
    uint8_t* dataBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));

#ifdef _DEBUG
    printf("--> %s\n", __FUNCTION__);
#endif

    if (dataBuffer == M_NULLPTR)
    {
        perror("calloc failure");
        return MEMORY_FAILURE;
    }
    if (SUCCESS == scsi_Read_Buffer(device,
                                    M_STATIC_CAST(uint8_t, SCSI_RB_ERROR_HISTORY) |
                                        M_STATIC_CAST(uint8_t, RD_BUF_ERR_HIST_MS_SNAPSHOT_INTERNAL_STATUS),
                                    SCSI_ERR_HIS_BUF_DIRECTORY_CREATE_SNAPSHOT, 0, LEGACY_DRIVE_SEC_SIZE, dataBuffer))
    {
        bool     islSupported       = false;
        uint32_t errorHistoryIter   = SCSI_ERROR_HISTORY_HEADER_LEN; // the entries start at offset 32 according to SPC4
        uint32_t errorHistoryLength = M_STATIC_CAST(uint32_t, M_BytesTo2ByteValue(dataBuffer[30], dataBuffer[31])) +
                                      SCSI_ERROR_HISTORY_HEADER_LEN;
        // we just pulled the error history directory. We need to go through each of the error history parameters until
        // we find the current/saved parameter for internal status log, otherwise the drive doesn't support internal
        // status log.
        for (errorHistoryIter = SCSI_ERROR_HISTORY_HEADER_LEN;
             errorHistoryIter < M_Min(errorHistoryLength, LEGACY_DRIVE_SEC_SIZE);
             errorHistoryIter += SCSI_ERROR_HISTORY_DIR_ENTRY_LEN) // each error history parameter is 8 bytes long
        {
            if (currentOrSaved && dataBuffer[errorHistoryIter + 1] == UINT8_C(0x01))
            {
                uint32_t length =
                    M_BytesTo4ByteValue(dataBuffer[errorHistoryIter + 4], dataBuffer[errorHistoryIter + 5],
                                        dataBuffer[errorHistoryIter + 6], dataBuffer[errorHistoryIter + 7]);
                if (length != UINT32_C(0))
                {
                    islLogToPull = dataBuffer[errorHistoryIter];
                    islSupported = true;
                    break;
                }
                else
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        print_str("Found telemetry log in error history but length is 0! Cannot pull the log!\n");
                    }
                    ret = NOT_SUPPORTED;
                }
            }
            else if (!currentOrSaved && dataBuffer[errorHistoryIter + 1] == UINT8_C(0x02))
            {
                uint32_t length =
                    M_BytesTo4ByteValue(dataBuffer[errorHistoryIter + 4], dataBuffer[errorHistoryIter + 5],
                                        dataBuffer[errorHistoryIter + 6], dataBuffer[errorHistoryIter + 7]);
                if (length != UINT32_C(0))
                {
                    islLogToPull = dataBuffer[errorHistoryIter];
                    islSupported = true;
                    break;
                }
                else
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        print_str("Found telemetry log in error history but length is 0! Cannot pull the log!\n");
                    }
                    ret = NOT_SUPPORTED;
                }
            }
        }
        if (islSupported)
        {
            uint32_t pageNumber = UINT32_C(0);
            // now we can pull the first page of internal status log and find whether the short/long pages are supported
            // by the device
            if (SUCCESS == scsi_Read_Buffer(device, SCSI_RB_ERROR_HISTORY, islLogToPull, pageNumber,
                                            LEGACY_DRIVE_SEC_SIZE, dataBuffer))
            {
                uint32_t pullChunkSize = telemetry_Default_Transfer_Size(
                    get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_DEFAULT));
                if (transferSizeBytes > UINT32_C(0))
                {
                    pullChunkSize = transferSizeBytes;
                }
                uint16_t reportedSmallSize  = UINT16_C(0);
                uint16_t reportedMediumSize = UINT16_C(0);
                uint16_t reportedLargeSize  = UINT16_C(0);
                uint32_t reportedXLargeSize = UINT32_C(0);
                uint32_t islPullingSize     = UINT32_C(0);
                uint8_t* temp               = M_NULLPTR;
                if (saveToFile)
                {
                    if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                       device, &isl, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                          filePath, "TELEMETRY", "bin"))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            printf("Saving to file: %s\n", isl->fullpath);
                        }
                        if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, LEGACY_DRIVE_SEC_SIZE,
                                                                  sizeof(uint8_t), LEGACY_DRIVE_SEC_SIZE, M_NULLPTR))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error writing to file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                            {
                                print_str("Error closing file!\n");
                            }
                            safe_free_aligned(&dataBuffer);
                            free_Secure_File_Info(&isl);
                            return ERROR_WRITING_FILE;
                        }
                        if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error flushing data!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                            {
                                print_str("Error closing file!\n");
                            }
                            safe_free_aligned(&dataBuffer);
                            free_Secure_File_Info(&isl);
                            return ERROR_WRITING_FILE;
                        }
                    }
                    else
                    {
                        if (isl != M_NULLPTR && isl->error == SEC_FILE_INSECURE_PATH)
                        {
                            ret = INSECURE_PATH;
                        }
                        else
                        {
                            ret = FILE_OPEN_ERROR;
                        }
                        safe_free_aligned(&dataBuffer);
                        free_Secure_File_Info(&isl);
                        return ret;
                    }
                }
                else
                {
                    if (0 != safe_memcpy(ptrData, dataSize, dataBuffer, LEGACY_DRIVE_SEC_SIZE))
                    {
                        safe_free_aligned(&dataBuffer);
                        return BAD_PARAMETER;
                    }
                }
                if (dataBuffer[0] == RESERVED) // SAS log
                {
                    reportedSmallSize  = M_BytesTo2ByteValue(dataBuffer[8], dataBuffer[9]);
                    reportedMediumSize = M_BytesTo2ByteValue(dataBuffer[10], dataBuffer[11]);
                    reportedLargeSize  = M_BytesTo2ByteValue(dataBuffer[12], dataBuffer[13]);
                    reportedXLargeSize =
                        M_BytesTo4ByteValue(dataBuffer[14], dataBuffer[15], dataBuffer[16], dataBuffer[17]);
                }
                else // ATA log (SAT translation somewhere below)
                {
                    reportedSmallSize  = M_BytesTo2ByteValue(dataBuffer[9], dataBuffer[8]);
                    reportedMediumSize = M_BytesTo2ByteValue(dataBuffer[11], dataBuffer[10]);
                    reportedLargeSize  = M_BytesTo2ByteValue(dataBuffer[13], dataBuffer[12]);
                }
                // check what the user requested us try and pull and set a size based off of what the drive reports
                // supporting (ex, if they asked for large, but only small is available, return the small information
                // set)
                if (islDataSet > TELEMETRY_LOG_MAX_DATA_SET || islDataSet < TELEMETRY_LOG_MIN_DATA_SET)
                {
                    // Set to largest possible space by default that the SAS spec supports
                    islDataSet = TELEMETRY_LOG_MAX_DATA_SET;
                }
                switch (islDataSet)
                {
                case TELEMETRY_LOG_XLARGE_DATA_SET: // X-large
                    islPullingSize = reportedXLargeSize;
                    if (islPullingSize > UINT32_C(0))
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_LARGE_DATA_SET: // large
                    islPullingSize = reportedLargeSize;
                    if (islPullingSize > UINT32_C(0))
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_MEDIUM_DATA_SET: // medium
                    islPullingSize = reportedMediumSize;
                    if (islPullingSize > UINT32_C(0))
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_SMALL_DATA_SET: // small
                    islPullingSize = reportedSmallSize;
                    break;
                }
                // increment pageNumber to 1 and reallocate the local data buffer
                pageNumber += UINT32_C(1);
                temp = C_CAST(uint8_t*, safe_realloc_aligned(dataBuffer, 512, pullChunkSize,
                                                             get_Device_IO_Minimum_Alignment(device)));
                if (temp == M_NULLPTR)
                {
                    safe_free_aligned(&dataBuffer);
                    perror("realloc failure");
                    return MEMORY_FAILURE;
                }
                dataBuffer = temp;
                if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                {
                    safe_free_aligned(&dataBuffer);
                    perror("Error setting memory to zero for data buffer before main loop pull");
                    return MEMORY_FAILURE;
                }
                // read the remaining data
                for (pageNumber = UINT32_C(1); pageNumber < islPullingSize;
                     pageNumber += (pullChunkSize / LEGACY_DRIVE_SEC_SIZE))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        if ((pageNumber - UINT32_C(1)) % UINT32_C(16) == UINT32_C(0))
                        {
                            print_str(".");
                            flush_stdout();
                        }
                    }
                    // adjust pullcheck size so we don't try and request anything that's not supported by the drive
                    if (pageNumber + (pullChunkSize / LEGACY_DRIVE_SEC_SIZE) > islPullingSize)
                    {
                        pullChunkSize = (islPullingSize - pageNumber) * LEGACY_DRIVE_SEC_SIZE;
                    }
                    // read each remaining chunk of the log
                    if (SUCCESS == scsi_Read_Buffer(device, SCSI_RB_ERROR_HISTORY, islLogToPull,
                                                    pageNumber * LEGACY_DRIVE_SEC_SIZE, pullChunkSize, dataBuffer))
                    {
                        // save to file, or copy to the ptr we were given
                        if (saveToFile)
                        {
                            if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, pullChunkSize, sizeof(uint8_t),
                                                                      pullChunkSize, M_NULLPTR))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error writing to file!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                return ERROR_WRITING_FILE;
                            }
                            if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error flushing data!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                return ERROR_WRITING_FILE;
                            }
                        }
                        else
                        {
                            if (0 != safe_memcpy(&ptrData[uint32_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE],
                                                 dataSize - (uint32_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE),
                                                 dataBuffer, uint32_to_sizet(pullChunkSize)))
                            {
                                safe_free_aligned(&dataBuffer);
                                return BAD_PARAMETER;
                            }
                        }
                    }
                    else
                    {
                        ret = FAILURE;
                        break;
                    }
                    if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                    {
                        perror("Error setting memory to zero for data buffer during main loop pull");
                        safe_free_aligned(&dataBuffer);
                        return MEMORY_FAILURE;
                    }
                }
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    print_str("\n");
                }
                if (saveToFile)
                {
                    secure_Flush_File(isl);
                    if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                    {
                        print_str("Error closing file!\n");
                    }
                }
            }
            else
            {
                ret = FAILURE;
            }
        }
        else
        {
            ret = NOT_SUPPORTED;
        }
    }
    else
    {
        // unable to read the error history directory from the device
        ret = FAILURE;
    }
    safe_free_aligned(&dataBuffer);
    free_Secure_File_Info(&isl);
    return ret;
}

M_PARAM_RO(1)
M_NONNULL_IF_NONZERO_PARAM(5, 6)
M_PARAM_WO_SIZE(5, 6)
M_NULL_TERM_STRING(7)
M_PARAM_RO(7)
static eReturnValues nvme_Pull_Telemetry_Log(const tDevice* M_NONNULL device,
                                             bool                     currentOrSaved,
                                             uint8_t                  islDataSet,
                                             bool                     saveToFile,
                                             uint8_t* M_NULLABLE      ptrData,
                                             uint32_t                 dataSize,
                                             const char* M_NULLABLE   filePath,
                                             uint32_t                 transferSizeBytes)
{
    eReturnValues   ret = SUCCESS;
    secureFileInfo* isl = M_NULLPTR;
    // Round up so an off-by-a-bit size never fails. LEGACY_DRIVE_SEC_SIZE must stay a power of two.
    if (transferSizeBytes)
    {
        if (transferSizeBytes > UINT32_MAX - (LEGACY_DRIVE_SEC_SIZE - 1))
        {
            return BAD_PARAMETER;
        }
        transferSizeBytes = unsigned_int_round_up_power2(transferSizeBytes, LEGACY_DRIVE_SEC_SIZE);
    }
    uint8_t* dataBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (dataBuffer == M_NULLPTR)
    {
        perror("calloc failure");
        return MEMORY_FAILURE;
    }
    // check if the nvme telemetry log is supported in the identify data
    if (device->drive_info.IdentifyData.nvme.ctrl.lpa &
        BIT3) // If this bit is set, then BOTH host and controller initiated are supported
    {
        uint8_t islLogToPull = UINT8_C(0);
        if (currentOrSaved)
        {
            // current/host
            islLogToPull = NVME_LOG_TELEMETRY_HOST_ID;
        }
        else
        {
            // saved/controller
            islLogToPull = NVME_LOG_TELEMETRY_CTRL_ID;
        }
        {
            if (saveToFile)
            {
                if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                   device, &isl, NAMING_SERIAL_NUMBER_DATE_TIME,
                                                                      filePath, "TELEMETRY", "bin"))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        printf("Saving Telemetry log to file: %s\n", isl->fullpath);
                    }
                }
                else
                {
                    if (isl != M_NULLPTR && isl->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&dataBuffer);
                    free_Secure_File_Info(&isl);
                    return ret;
                }
            }
            // read the first sector of the log with the trigger bit set
            nvmeGetLogPageCmdOpts telemOpts;
            M_INITIALIZE_STRUCTURE(&telemOpts, sizeof(nvmeGetLogPageCmdOpts));
            telemOpts.dataLen = UINT32_C(512);
            telemOpts.addr    = dataBuffer;
            telemOpts.nsid    = NVME_ALL_NAMESPACES;
            telemOpts.lid     = islLogToPull;
            telemOpts.lsp     = UINT32_C(1); // This will be shifted into bit 8
            telemOpts.offset  = UINT64_C(0);
            if (SUCCESS == nvme_Get_Log_Page(device, &telemOpts))
            {
                // now we need to check the sizes reported for the log and what the user is requesting to pull (and save
                // what we just read to a file)
                uint16_t reportedSmallSize  = UINT16_C(0);
                uint16_t reportedMediumSize = UINT16_C(0);
                uint16_t reportedLargeSize  = UINT16_C(0);
                uint32_t reportedXLargeSize = UINT32_C(0);
                uint32_t islPullingSize     = UINT32_C(0);
                uint32_t pageNumber         = UINT32_C(0); // keep track of the offset we are reading/saving
                uint32_t pullChunkSize = telemetry_Default_Transfer_Size(
                    get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE));
                if (transferSizeBytes > UINT32_C(0))
                {
                    pullChunkSize = transferSizeBytes;
                }
                uint8_t* temp = M_NULLPTR;
                // saving first page to file
                if (saveToFile)
                {
                    if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                                              LEGACY_DRIVE_SEC_SIZE, M_NULLPTR))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error writing data to a file!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        safe_free_aligned(&dataBuffer);
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        safe_free_aligned(&dataBuffer);
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                }
                else
                {
                    if (0 != safe_memcpy(ptrData, dataSize, dataBuffer, LEGACY_DRIVE_SEC_SIZE))
                    {
                        safe_free_aligned(&dataBuffer);
                        return BAD_PARAMETER;
                    }
                }
                // getting isl sizes (little endian)
                reportedSmallSize  = M_BytesTo2ByteValue(dataBuffer[9], dataBuffer[8]);
                reportedMediumSize = M_BytesTo2ByteValue(dataBuffer[11], dataBuffer[10]);
                reportedLargeSize  = M_BytesTo2ByteValue(dataBuffer[13], dataBuffer[12]);
                if (device->drive_info.IdentifyData.nvme.ctrl.lpa & BIT6)
                {
                    reportedXLargeSize =
                        M_BytesTo4ByteValue(dataBuffer[19], dataBuffer[18], dataBuffer[17], dataBuffer[16]);
                }
                // check what the user requested us try and pull and set a size based off of what the drive reports
                // supporting (ex, if they asked for large, but only small is available, return the small information
                // set)
                if (islDataSet > TELEMETRY_LOG_MAX_DATA_SET || islDataSet < TELEMETRY_LOG_MIN_DATA_SET)
                {
                    // Set to largest possible space by default that the NVMe spec supports
                    islDataSet = TELEMETRY_LOG_MAX_DATA_SET;
                }
                switch (islDataSet)
                {
                case TELEMETRY_LOG_XLARGE_DATA_SET: // X-large
                    islPullingSize = reportedXLargeSize;
                    if (islPullingSize > 0)
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_LARGE_DATA_SET: // large
                    islPullingSize = reportedLargeSize;
                    if (islPullingSize > 0)
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_MEDIUM_DATA_SET: // medium
                    islPullingSize = reportedMediumSize;
                    if (islPullingSize > 0)
                    {
                        break;
                    }
                    M_FALLTHROUGH;
                case TELEMETRY_LOG_SMALL_DATA_SET: // small
                    islPullingSize = reportedSmallSize;
                    break;
                }
                // increment pageNumber to 1 and reallocate the local data buffer
                pageNumber += UINT32_C(1);
                temp = C_CAST(uint8_t*, safe_realloc_aligned(dataBuffer, 512, pullChunkSize,
                                                             get_Device_IO_Minimum_Alignment(device)));
                if (temp == M_NULLPTR)
                {
                    safe_free_aligned(&dataBuffer);
                    perror("realloc failure");
                    return MEMORY_FAILURE;
                }
                dataBuffer     = temp;
                telemOpts.addr = dataBuffer; // update the data buffer after the reallocation - TJE
                if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                {
                    perror("Error setting memory to zero for data buffer before main loop pull");
                    safe_free_aligned(&dataBuffer);
                    return MEMORY_FAILURE;
                }
                // read the remaining data
                for (pageNumber = UINT32_C(1); pageNumber < islPullingSize;
                     pageNumber += C_CAST(uint32_t, (pullChunkSize / LEGACY_DRIVE_SEC_SIZE)))
                {
                    if (VERBOSITY_QUIET < device->deviceVerbosity)
                    {
                        if ((pageNumber - UINT32_C(1)) % UINT32_C(16) == UINT32_C(0))
                        {
                            print_str(".");
                            flush_stdout();
                        }
                    }
                    // adjust pullcheck size so we don't try and request anything that's not supported by the drive
                    if (pageNumber + (pullChunkSize / LEGACY_DRIVE_SEC_SIZE) > islPullingSize)
                    {
                        pullChunkSize = C_CAST(uint32_t, (islPullingSize - pageNumber)) * LEGACY_DRIVE_SEC_SIZE;
                    }
                    // read each remaining chunk with the trigger bit set to 1 as thats what nvme-cli is doing - Deb
                    telemOpts.lsp     = UINT32_C(1);
                    telemOpts.offset  = C_CAST(uint64_t, pageNumber) * UINT64_C(512);
                    telemOpts.dataLen = pullChunkSize;
                    if (SUCCESS == nvme_Get_Log_Page(device, &telemOpts))
                    {
                        // save to file, or copy to the ptr we were given
                        if (saveToFile)
                        {
                            if (SEC_FILE_SUCCESS != secure_Write_File(isl, dataBuffer, pullChunkSize, sizeof(uint8_t),
                                                                      pullChunkSize, M_NULLPTR))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error writing data to a file!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                free_Secure_File_Info(&isl);
                                return ERROR_WRITING_FILE;
                            }
                            if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                            {
                                if (VERBOSITY_QUIET < device->deviceVerbosity)
                                {
                                    perror("Error flushing data!\n");
                                }
                                if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                                {
                                    print_str("Error closing file!\n");
                                }
                                safe_free_aligned(&dataBuffer);
                                free_Secure_File_Info(&isl);
                                return ERROR_WRITING_FILE;
                            }
                        }
                        else
                        {
                            if (0 != safe_memcpy(&ptrData[uint32_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE],
                                                 dataSize - (uint32_to_sizet(pageNumber) * LEGACY_DRIVE_SEC_SIZE),
                                                 dataBuffer, uint32_to_sizet(pullChunkSize)))
                            {
                                safe_free_aligned(&dataBuffer);
                                return BAD_PARAMETER;
                            }
                        }
                    }
                    else
                    {
                        ret = FAILURE;
                        break;
                    }
                    if (0 != safe_memset(dataBuffer, pullChunkSize, 0, pullChunkSize))
                    {
                        perror("Error setting memory for data buffer");
                        safe_free_aligned(&dataBuffer);
                        return MEMORY_FAILURE;
                    }
                }
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    print_str("\n");
                }
                if (saveToFile)
                {
                    if (SEC_FILE_SUCCESS != secure_Flush_File(isl))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                        {
                            print_str("Error closing file!\n");
                        }
                        free_Secure_File_Info(&isl);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(isl))
                    {
                        print_str("Error closing file!\n");
                    }
                }
            }
            else
            {
                ret = FAILURE;
            }
        }
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    free_Secure_File_Info(&isl);
    safe_free_aligned(&dataBuffer);
    return ret;
}

M_PARAM_RO(1)
M_NONNULL_IF_NONZERO_PARAM(5, 6)
M_PARAM_WO_SIZE(5, 6)
M_NULL_TERM_STRING(7)
M_PARAM_RO(7)
OPENSEA_OPERATIONS_API eReturnValues pull_Telemetry_Log(const tDevice* M_NONNULL device,
                                                        bool                     currentOrSaved,
                                                        uint8_t                  islDataSet,
                                                        bool                     saveToFile,
                                                        uint8_t* M_NULLABLE      ptrData,
                                                        uint32_t                 dataSize,
                                                        const char* M_NULLABLE   filePath,
                                                        uint32_t                 transferSizeBytes)
{
    eReturnValues ret = NOT_SUPPORTED;
    switch (get_Device_DriveType(device))
    {
    case ATA_DRIVE:
        ret = ata_Pull_Telemetry_Log(device, currentOrSaved, islDataSet, saveToFile, ptrData, dataSize, filePath,
                                     transferSizeBytes);
        break;
    case NVME_DRIVE:
        ret = nvme_Pull_Telemetry_Log(device, currentOrSaved, islDataSet, saveToFile, ptrData, dataSize, filePath,
                                      transferSizeBytes);
        break;
    case SCSI_DRIVE:
        ret = scsi_Pull_Telemetry_Log(device, currentOrSaved, islDataSet, saveToFile, ptrData, dataSize, filePath,
                                      transferSizeBytes);
        break;
    default:
        break;
    }
    return ret;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues print_Supported_Logs(const tDevice* M_NONNULL device, uint64_t flags)
{
    eReturnValues retStatus = NOT_SUPPORTED;

    switch (get_Device_DriveType(device))
    {
    case ATA_DRIVE:
        retStatus = print_Supported_ATA_Logs(device, flags);
        break;
    case SCSI_DRIVE:
        retStatus = print_Supported_SCSI_Logs(device, flags);
        break;
    case NVME_DRIVE:
        retStatus = print_Supported_NVMe_Logs(device, flags);
        break;
    default:
        break;
    }

    return retStatus;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues print_Supported_SCSI_Logs(const tDevice* M_NONNULL device, uint64_t flags)
{
    eReturnValues retStatus = NOT_SUPPORTED;
    uint8_t*      logBuffer = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (logBuffer == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }
    bool subpagesSupported = true;
    bool gotListOfPages    = true;
    M_USE_UNUSED(flags);
    if (SUCCESS != scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, LP_SUPPORTED_LOG_PAGES_AND_SUBPAGES, 0xFF,
                                      0, logBuffer, LEGACY_DRIVE_SEC_SIZE))
    {
        // either device doesn't support logs, or it just doesn't support subpages, so let's try reading the list of
        // supported pages (no subpages) before saying we need to dummy up the list
        if (SUCCESS != scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, LP_SUPPORTED_LOG_PAGES, 0, 0, logBuffer,
                                          LEGACY_DRIVE_SEC_SIZE))
        {
            gotListOfPages = false;
        }
        else
        {
            subpagesSupported = false;
        }
    }
    if (gotListOfPages)
    {
        retStatus = SUCCESS;
        uint32_t logPageIter =
            LOG_PAGE_HEADER_LENGTH; // log page descriptors start on offset 4 and are 2 bytes long each
        uint16_t supportedPagesLength = M_BytesTo2ByteValue(logBuffer[2], logBuffer[3]);
        uint8_t  incrementAmount      = subpagesSupported ? 2 : 1;
        uint16_t pageLength           = UINT16_C(0); // for each page in the supported buffer so we can report the size
        DECLARE_ZERO_INIT_ARRAY(uint8_t, logPage, 4);
        bool vsHeaderPrinted       = false;
        bool reservedHeaderPrinted = false;
        print_str("\n  Page Code  :  Subpage Code  :  Size (Bytes)\n");
        for (; logPageIter <
               M_Min(M_STATIC_CAST(uint32_t, supportedPagesLength) + LOG_PAGE_HEADER_LENGTH, LEGACY_DRIVE_SEC_SIZE);
             logPageIter += incrementAmount)
        {
            uint8_t pageCode    = logBuffer[logPageIter] & 0x3F;
            uint8_t subpageCode = UINT8_C(0);
            pageLength          = 0;
            if (subpagesSupported)
            {
                subpageCode = logBuffer[logPageIter + 1];
            }
            // page codes 30h to 3Eh are vendor specific
            if (pageCode >= 0x30 && pageCode <= 0x3E && !vsHeaderPrinted)
            {
                // vendor specific log page
                print_str("\t\t------------------\n");
                print_str("\tDEVICE VENDOR SPECIFIC LOGS\n");
                print_str("\t\t------------------\n");
                vsHeaderPrinted = true;
            }
            else if (pageCode > 0x3E && !reservedHeaderPrinted)
            {
                // this page and subpages are marked as reserved!
                print_str("\t\t------------------\n");
                print_str("\tRESERVED LOGS\n");
                print_str("\t\t------------------\n");
                reservedHeaderPrinted = true;
            }
            if (SUCCESS ==
                scsi_Log_Sense_Cmd(device, false, LPC_CUMULATIVE_VALUES, pageCode, subpageCode, 0, logPage, 4))
            {
                pageLength = M_BytesTo2ByteValue(logPage[2], logPage[3]);
            }
            if (pageLength > 0)
            {
                printf("   %2" PRIu8 " (%02" PRIX8 "h)  :   %3" PRIu8 " (%02" PRIX8 "h)    :   %" PRIu32 "\n", pageCode,
                       pageCode, subpageCode, subpageCode, pageLength + LOG_PAGE_HEADER_LENGTH);
            }
            else
            {
                printf("   %2" PRIu8 " (%02" PRIX8 "h)  :   %3" PRIu8 " (%02" PRIX8 "h)    :   Unknown\n", pageCode,
                       pageCode, subpageCode, subpageCode);
            }
        }
    }
    else
    {
        print_str("SCSI Logs not supported on this device.\n");
    }
    safe_free_aligned(&logBuffer);
    return retStatus;
}

// NOTE: smartAccess & gplAccess are used to show how a log can be read based on drive reporting.
//       driveReportBug exists for noting that a drive is incorrectly reporting access for certain logs.
static void format_print_ata_logs_info(uint8_t  log,
                                       uint32_t logSize,
                                       bool     smartAccess,
                                       bool     gplAccess,
                                       bool     driveReportBug)
{
#define ATA_LOG_ACCESS_STRING_LENGTH SIZE_T_C(10)
    DECLARE_ZERO_INIT_ARRAY(char, access, ATA_LOG_ACCESS_STRING_LENGTH);
    if (smartAccess)
    {
        if (0 != safe_strcat(access, ATA_LOG_ACCESS_STRING_LENGTH, "SL"))
            M_UNLIKELY
            {
                perror("Error concatenating ATA log info before output");
            }
    }
    if (gplAccess)
    {
        if (smartAccess)
        {
            if (0 != safe_strcat(access, ATA_LOG_ACCESS_STRING_LENGTH, ", "))
                M_UNLIKELY
                {
                    perror("Error concatenating ATA log info before output");
                }
        }
        if (0 != safe_strcat(access, ATA_LOG_ACCESS_STRING_LENGTH, "GPL"))
            M_UNLIKELY
            {
                perror("Error concatenating ATA log info before output");
            }
    }
    if (driveReportBug)
    {
        if (0 != safe_strcat(access, ATA_LOG_ACCESS_STRING_LENGTH, " !"))
            M_UNLIKELY
            {
                perror("Error concatenating ATA log info before output");
            }
    }
    printf("   %3" PRIu8 " (%02" PRIX8 "h)   :     %-5" PRIu32 "      :    %-10" PRIu32 " :   %-10s\n", log, log,
           (logSize / ATA_LOG_PAGE_LEN_BYTES), logSize, access);
}

// To be portable between old & new, SMART and GPL, we need to read both GPL and SMART directory. Combine the results,
// then show them on screen.
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues print_Supported_ATA_Logs(const tDevice* M_NONNULL device, uint64_t flags)
{
    eReturnValues retStatus           = NOT_SUPPORTED;
    bool          legacyDriveNoLogDir = false;
    uint8_t* gplLogBuffer = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(ATA_LOG_PAGE_LEN_BYTES, sizeof(uint8_t),
                                                                             get_Device_IO_Minimum_Alignment(device)));
    uint8_t* smartLogBuffer =
        M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(ATA_LOG_PAGE_LEN_BYTES, sizeof(uint8_t),
                                                         get_Device_IO_Minimum_Alignment(device)));
    M_USE_UNUSED(flags);
    if (smartLogBuffer != M_NULLPTR)
    {
        if (is_SMART_Enabled(device) && is_SMART_Error_Logging_Supported(device))
        {
            retStatus = ata_SMART_Read_Log(device, ATA_LOG_DIRECTORY, smartLogBuffer, ATA_LOG_PAGE_LEN_BYTES);
            if (retStatus != SUCCESS && retStatus != WARN_INVALID_CHECKSUM)
            {
                legacyDriveNoLogDir = true; // for old drives that do not support multi-sector logs we will rely on
                                            // Identify/SMART data bits to generate the output
                safe_free_aligned(&smartLogBuffer);
            }
        }
        else
        {
            safe_free_aligned(&smartLogBuffer);
        }
    }
    if (gplLogBuffer != M_NULLPTR)
    {
        if (device->drive_info.ata_Options.generalPurposeLoggingSupported)
        {
            if (SUCCESS !=
                send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_DIRECTORY, 0, gplLogBuffer, ATA_LOG_PAGE_LEN_BYTES, 0))
            {
                safe_free_aligned(&gplLogBuffer);
            }
        }
        else
        {
            safe_free_aligned(&gplLogBuffer);
        }
    }
    if (gplLogBuffer || smartLogBuffer || legacyDriveNoLogDir)
    {
        uint8_t  log           = UINT16_C(0);
        uint32_t gplLogSize    = UINT32_C(0);
        uint32_t smartLogSize  = UINT32_C(0);
        bool     bug           = false;
        bool     atLeastOneBug = false;
        print_str("\nAccess Types:\n");
        print_str("------------\n");
        print_str("  SL - SMART Log\n");
        print_str(" GPL - General Purpose Log\n\n");

        print_str("\n  Log Address  :   # of Pages   :  Size (Bytes) :   Access\n");
        print_str("---------------:----------------:---------------:-------------\n");
        for (log = 0; log < 0x80; log++)
        {
            bug          = false;
            gplLogSize   = UINT32_C(0);
            smartLogSize = UINT32_C(0);
            if (gplLogBuffer)
            {
                gplLogSize = get_ATA_Log_Size_From_Directory(gplLogBuffer, log);
            }
            if (smartLogBuffer)
            {
                smartLogSize = get_ATA_Log_Size_From_Directory(smartLogBuffer, log);
            }
            else if (legacyDriveNoLogDir)
            {
                // special case for old drives that support only single sector logs. In this case they do not support
                // the smart directory So for each log being looked at, dummy up the size
                switch (log)
                {
                case ATA_LOG_SUMMARY_SMART_ERROR_LOG:
                    smartLogSize = UINT16_C(512);
                    break;
                case ATA_LOG_COMPREHENSIVE_SMART_ERROR_LOG:
                    if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word080)) &&
                        (le16_to_host(device->drive_info.IdentifyData.ata.Word080) & 0xFFC0))
                    {
                        smartLogSize = UINT16_C(512);
                    }
                    break;
                case ATA_LOG_SMART_SELF_TEST_LOG:
                    if (is_Self_Test_Supported(device))
                    {
                        smartLogSize = UINT16_C(512);
                    }
                    break;
                case ATA_LOG_SELECTIVE_SELF_TEST_LOG:
                    if (is_Self_Test_Supported(device) && is_Selective_Self_Test_Supported(device))
                    {
                        smartLogSize = UINT16_C(512);
                    }
                    break;
                default:
                    smartLogSize = UINT32_C(0);
                    break;
                }
            }
            // Here we need to check if the drive is reporting certain logs that are only accessible with GPL or only
            // with SMART to set the "bug" field
            switch (log)
            {
                // smart only
            case ATA_LOG_SUMMARY_SMART_ERROR_LOG:
            case ATA_LOG_COMPREHENSIVE_SMART_ERROR_LOG:
            case ATA_LOG_SMART_SELF_TEST_LOG:
            case ATA_LOG_SELECTIVE_SELF_TEST_LOG:
                if (gplLogSize > UINT32_C(0))
                {
                    bug = true;
                }
                break;
                // GPL only
            case ATA_LOG_EXTENDED_COMPREHENSIVE_SMART_ERROR_LOG:
            case ATA_LOG_EXTENDED_SMART_SELF_TEST_LOG:
            case ATA_LOG_POWER_CONDITIONS:
            case ATA_LOG_DEVICE_STATISTICS_NOTIFICATION:
            case ATA_LOG_PENDING_DEFECTS_LOG:
            case ATA_LOG_SENSE_DATA_FOR_SUCCESSFUL_NCQ_COMMANDS:
            case ATA_LOG_NCQ_COMMAND_ERROR_LOG:
            case ATA_LOG_SATA_PHY_EVENT_COUNTERS_LOG:
            case ATA_LOG_SATA_NCQ_QUEUE_MANAGEMENT_LOG:
            case ATA_LOG_SATA_NCQ_SEND_AND_RECEIVE_LOG:
            case ATA_LOG_HYBRID_INFORMATION:
            case ATA_LOG_REBUILD_ASSIST:
            case ATA_LOG_OUT_OF_BAND_MANAGEMENT_CONTROL_LOG:
            case ATA_LOG_COMMAND_DURATION_LIMITS_LOG:
            case ATA_LOG_LBA_STATUS:
            case ATA_LOG_STREAMING_PERFORMANCE:
            case ATA_LOG_WRITE_STREAM_ERROR_LOG:
            case ATA_LOG_READ_STREAM_ERROR_LOG:
            case ATA_LOG_DELAYED_LBA_LOG:
            case ATA_LOG_CURRENT_DEVICE_INTERNAL_STATUS_DATA_LOG:
            case ATA_LOG_SAVED_DEVICE_INTERNAL_STATUS_DATA_LOG:
            case ATA_LOG_SECTOR_CONFIGURATION_LOG:
            case ATA_LOG_CAPACITY_MODELNUMBER_MAPPING:
                if (smartLogSize > UINT32_C(0))
                {
                    bug = true;
                }
                break;
            default: // unknown log, or not a possible problem log. At this point in time, any thing not already in this
                     // list, likely no longer matters as it's almost all GPL only access or combination.
                bug = false;
                break;
            }
            if (bug)
            {
                atLeastOneBug = true;
            }
            if (smartLogSize > UINT16_C(0) || gplLogSize > UINT16_C(0))
            {
                format_print_ata_logs_info(log, M_Max(gplLogSize, smartLogSize), M_ToBool(smartLogSize),
                                           M_ToBool(gplLogSize), bug);
            }
        }
        bug = false;
        print_str("\t\t------------------\n");
        print_str("\t\tHOST SPECIFIC LOGS\n");
        print_str("\t\t------------------\n");
        for (log = 0x80; log < 0xA0; log++)
        {
            bug          = false;
            gplLogSize   = UINT32_C(0);
            smartLogSize = UINT32_C(0);
            if (gplLogBuffer != M_NULLPTR)
            {
                gplLogSize = get_ATA_Log_Size_From_Directory(gplLogBuffer, log);
            }
            if (smartLogBuffer != M_NULLPTR)
            {
                smartLogSize = get_ATA_Log_Size_From_Directory(smartLogBuffer, log);
            }
            if (smartLogSize > UINT16_C(0) || gplLogSize > UINT16_C(0))
            {
                format_print_ata_logs_info(log, M_Max(gplLogSize, smartLogSize), M_ToBool(smartLogSize),
                                           M_ToBool(gplLogSize), bug);
            }
        }
        print_str("\t\t------------------\n");
        print_str("\tDEVICE VENDOR SPECIFIC LOGS\n");
        print_str("\t\t------------------\n");
        for (log = 0xA0; log < 0xE0; log++)
        {
            bug          = false;
            gplLogSize   = UINT32_C(0);
            smartLogSize = UINT32_C(0);
            if (gplLogBuffer != M_NULLPTR)
            {
                gplLogSize = get_ATA_Log_Size_From_Directory(gplLogBuffer, log);
            }
            if (smartLogBuffer != M_NULLPTR)
            {
                smartLogSize = get_ATA_Log_Size_From_Directory(smartLogBuffer, log);
            }
            if (smartLogSize > UINT16_C(0) || gplLogSize > UINT16_C(0))
            {
                format_print_ata_logs_info(log, M_Max(gplLogSize, smartLogSize), M_ToBool(smartLogSize),
                                           M_ToBool(gplLogSize), bug);
            }
        }
        print_str("\t\t------------------\n");
        for (log = 0xE0; log >= 0xE0 /*To detect when we get to FF and roll over to zero*/; log++)
        {
            bug          = false;
            gplLogSize   = UINT32_C(0);
            smartLogSize = UINT32_C(0);
            if (gplLogBuffer != M_NULLPTR)
            {
                gplLogSize = get_ATA_Log_Size_From_Directory(gplLogBuffer, log);
            }
            if (smartLogBuffer != M_NULLPTR)
            {
                smartLogSize = get_ATA_Log_Size_From_Directory(smartLogBuffer, log);
            }
            if (smartLogSize > UINT16_C(0) || gplLogSize > UINT16_C(0))
            {
                format_print_ata_logs_info(log, M_Max(gplLogSize, smartLogSize), M_ToBool(smartLogSize),
                                           M_ToBool(gplLogSize), bug);
            }
        }
        safe_free_aligned(&smartLogBuffer);
        safe_free_aligned(&gplLogBuffer);
        retStatus = SUCCESS; // set success if we were able to get at least one of the log directories to use
        if (legacyDriveNoLogDir)
        {
            print_str("\nNOTE: SMART log detection came from identify & smart data bits. This device\n");
            print_str("      does not support the SMART log directory, and therefore no multi-sector\n");
            print_str("      logs either. It may not be possible to get all possible logs on this device.\n\n");
        }
        if (atLeastOneBug)
        {
            print_str("\nWARNING - At least one log was reported in a non-standard way (GPL log in SMART\n");
            print_str("          or SMART in GPL). Because of this, the access type may be incorrect on\n");
            print_str("          other non-standard logs. This may also lead to strange behavior when\n");
            print_str("          trying to get access to some of the logs since they are not being\n");
            print_str("          reported appropriately. The incorrectly reported logs will have a \"!\"\n");
            print_str("          in the access column.\n\n");
        }
    }
    else
    {
        retStatus = NOT_SUPPORTED;
    }

    return retStatus;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues print_Supported_NVMe_Logs(const tDevice* M_NONNULL device, uint64_t flags)
{
    eReturnValues retStatus               = NOT_SUPPORTED;
    bool          readSupporteLogPagesLog = false;
    bool          dummyFromIdentify       = false;
    M_USE_UNUSED(flags);

    if (device->drive_info.IdentifyData.nvme.ctrl.lpa & BIT5)
    {
        readSupporteLogPagesLog = true;
    }
    else if (is_Seagate_Family(device) == SEAGATE_VENDOR_SSD_PJ)
    {
        logPageMap            suptLogPage;
        nvmeGetLogPageCmdOpts suptLogOpts;

        M_INITIALIZE_STRUCTURE(&suptLogPage, sizeof(logPageMap));
        M_INITIALIZE_STRUCTURE(&suptLogOpts, sizeof(nvmeGetLogPageCmdOpts));
        suptLogOpts.addr    = C_CAST(uint8_t*, &suptLogPage);
        suptLogOpts.dataLen = sizeof(logPageMap);
        suptLogOpts.lid     = 0xC5;
        suptLogOpts.nsid    = 0; // controller data
        if (SUCCESS == nvme_Get_Log_Page(device, &suptLogOpts))
        {
            uint32_t numPage = le32_to_host(suptLogPage.numLogPages);
            // Check if a bogus number is returned as the C5 log may be used differently on some products
            // There needs to be a better filter as this C5 page was for 2 known products and newer ones have very
            // different designs
            if (numPage > MAX_SUPPORTED_LOG_PAGE_ENTRIES || numPage == 0)
            {
                dummyFromIdentify = true;
            }
            else
            {
                uint32_t page = UINT32_C(0);
                retStatus     = SUCCESS;
                print_str("\n  Log Pages  :   Signature    :    Version\n");
                print_str("-------------:----------------:--------------\n");
                for (page = 0; page < numPage && page < MAX_SUPPORTED_LOG_PAGE_ENTRIES; page++)
                {
                    if (le32_to_host(suptLogPage.logPageEntry[page].logPageID) < 0xC0)
                    {
                        printf("  %3" PRIu32 " (%02" PRIX32 "h)  :   %-10" PRIX32 "   :    %-10" PRIu32 "\n",
                               le32_to_host(suptLogPage.logPageEntry[page].logPageID),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageID),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageSignature),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageVersion));
                    }
                }
                print_str("\t\t------------------\n");
                print_str("\tDEVICE VENDOR SPECIFIC LOGS\n");
                print_str("\t\t------------------\n");
                for (page = 0; page < numPage && page < MAX_SUPPORTED_LOG_PAGE_ENTRIES; page++)
                {
                    if (le32_to_host(suptLogPage.logPageEntry[page].logPageID) >= 0xC0)
                    {
                        printf("  %3" PRIu32 " (%02" PRIX32 "h)  :   %-10" PRIX32 "   :    %-10" PRIu32 "\n",
                               le32_to_host(suptLogPage.logPageEntry[page].logPageID),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageID),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageSignature),
                               le32_to_host(suptLogPage.logPageEntry[page].logPageVersion));
                    }
                }
            }
        }
        else
        {
            dummyFromIdentify = true;
        }
    }
    else
    {
        // in this case the supported log pages MAY be supported, but may not be.
        // So if it is not supported, dummy up a response based on other reported identify data bits and which logs are
        // mandatory in the NVMe specs.
        readSupporteLogPagesLog = true;
        dummyFromIdentify       = true;
    }

    if (readSupporteLogPagesLog)
    {
        uint8_t* supportedLogsPage = M_REINTERPRET_CAST(
            uint8_t*, safe_calloc_aligned(1024, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        if (supportedLogsPage != M_NULLPTR)
        {
            nvmeGetLogPageCmdOpts suptLogOpts;
            M_INITIALIZE_STRUCTURE(&suptLogOpts, sizeof(nvmeGetLogPageCmdOpts));
            suptLogOpts.addr    = supportedLogsPage;
            suptLogOpts.dataLen = 1024;
            suptLogOpts.lid     = 0;
            suptLogOpts.nsid    = 0; // controller data
            if (SUCCESS == nvme_Get_Log_Page(device, &suptLogOpts))
            {
                bool printedFabrics      = false;
                bool printedIOCmdSet     = false;
                bool printedVendorUnique = false;
                retStatus                = SUCCESS;
                print_str("\n  Log Pages (from supported pages log page)\n");
                for (uint16_t offset = UINT16_C(0); offset < UINT16_C(1024); offset += UINT16_C(4))
                {
                    // Using this macro so we don't have endianness issues with straight assignments or pointers - TJE
                    uint32_t currentLog =
                        M_BytesTo4ByteValue(supportedLogsPage[offset + 3], supportedLogsPage[offset + 2],
                                            supportedLogsPage[offset + 1], supportedLogsPage[offset + 0]);
                    if (currentLog & BIT0)
                    {
                        uint16_t logNumber = offset / 4;
                        if (!printedFabrics && logNumber >= 0x70 && logNumber <= 0x7F)
                        {
                            print_str("\t\t------------------\n");
                            print_str("\tNVMe Over Fabrics Logs\n");
                            print_str("\t\t------------------\n");
                            printedFabrics = true;
                        }
                        if (!printedIOCmdSet && logNumber >= 0x80 && logNumber <= 0xBF)
                        {
                            print_str("\t\t------------------\n");
                            print_str("\tIO Command Set Specific Logs\n");
                            print_str("\t\t------------------\n");
                            printedIOCmdSet = true;
                        }
                        if (!printedVendorUnique && logNumber >= 0xC0)
                        {
                            print_str("\t\t------------------\n");
                            print_str("\tDevice Vendor Specific Logs\n");
                            print_str("\t\t------------------\n");
                            printedVendorUnique = true;
                        }
                        printf("  %3" PRIu16 " (%02" PRIX16 "h)\n", logNumber, logNumber);
                    }
                }
            }
            else if (!dummyFromIdentify)
            {
                // something went wrong, so fall back to dummying it up from identify bits
                dummyFromIdentify = true;
            }
            safe_free_aligned(&supportedLogsPage);
        }
        else
        {
            retStatus = MEMORY_FAILURE;
        }
    }

    if (dummyFromIdentify)
    {
        print_str("\n  Log Pages  (Generated based on identify data) \n");
        // 01 = error information always supported
        print_str("   1 (01h)\n");
        // 02 = SMART/health information always supported
        print_str("   2 (02h)\n");
        // 03 = firwmare slot info??? always supported???
        print_str("   3 (03h)\n");
        // 04 = changed namespace list ??? oaes bit8
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.oaes) & BIT8)
        {
            print_str("   4 (04h)\n");
        }
        // 05 = lpa bit 1 = commands supported and affects log
        if (device->drive_info.IdentifyData.nvme.ctrl.lpa & BIT1)
        {
            print_str("   5 (05h)\n");
        }
        // 06 = device self test (look for bit in identify data for support of DST feature)
        if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oacs) & BIT4)
        {
            print_str("   6 (06h)\n");
        }
        // 07 & 08 = lpa bit 3telemetry host initiated and telepemtry controller initiated log pages
        if (device->drive_info.IdentifyData.nvme.ctrl.lpa & BIT3)
        {
            print_str("   7 (07h)\n");
            print_str("   8 (08h)\n");
        }
        // 09 = endurance group info - support in controller attributes ctratt bit4
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.ctratt) & BIT4)
        {
            print_str("   9 (09h)\n");
        }
        // 0A = predictable latency per NVM set - support in controller attributes ctratt bit5
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.ctratt) & BIT5)
        {
            print_str("  10 (0Ah)\n");
        }
        // 0B = predictable latency event aggregate - - oaes bit12
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.oaes) & BIT12)
        {
            print_str("  11 (0Bh)\n");
        }
        // 0C = asymestric namespace access - anacap bit0 in controller identify??? or bit3 CMIC??? or oaes bit11???
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.oaes) & BIT11)
        {
            print_str("  12 (0Ch)\n");
        }
        // 0D = lpa bit 4 = persistent event log
        if (device->drive_info.IdentifyData.nvme.ctrl.lpa & BIT4)
        {
            print_str("  13 (0Dh)\n");
        }
        // 0E = LBA status information - get LBA status capability in OACS
        if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oacs) & BIT9)
        {
            print_str("  14 (0Eh)\n");
        }
        // 0F = endurance group aggregate????     oeas bit14
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.oaes) & BIT14)
        {
            print_str("  15 (0Fh)\n");
        }
        // 70 = discovery - NVMe over fabrics????
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.oaes) & BIT31)
        {
            print_str("\t\t------------------\n");
            print_str("\tNVMe Over Fabrics Logs\n");
            print_str("\t\t------------------\n");
            print_str(" 112 (70h)\n");
        }
        if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oncs) & BIT5 ||
            le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.sanicap) > 0)
        {
            print_str("\t\t------------------\n");
            print_str("\tIO Command Set Specific Logs\n");
            print_str("\t\t------------------\n");
        }
        // 80 = reservation notification - check for reservations support
        if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oncs) & BIT5)
        {
            print_str(" 128 (80h)\n");
        }
        // 81 = Sanitize status - check for sanitize support
        if (le32_to_host(device->drive_info.IdentifyData.nvme.ctrl.sanicap) > UINT32_C(0))
        {
            print_str(" 129 (81h)\n");
        }
        retStatus = SUCCESS;
    }

    return retStatus;
}

// This function needs a proper rewrite to allow pulling with offsets, other log sizes, pulling to a buffer, and more
// like the SCSI and ATA functions.
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues pull_Supported_NVMe_Logs(const tDevice* M_NONNULL device,
                                                              uint8_t                  logNum,
                                                              eLogPullMode             mode,
                                                              uint32_t                 nvmeLogSizeBytes)
{
    eReturnValues         retStatus = SUCCESS;
    uint64_t              size      = nvmeLogSizeBytes; // set this for now
    uint8_t*              logBuffer = M_NULLPTR;
    nvmeGetLogPageCmdOpts cmdOpts;
    if (nvmeLogSizeBytes > UINT32_C(0) || ((nvme_Get_Log_Size(device, logNum, &size) == SUCCESS) && size))
    {
        M_INITIALIZE_STRUCTURE(&cmdOpts, sizeof(nvmeGetLogPageCmdOpts));
        logBuffer = M_REINTERPRET_CAST(uint8_t*, safe_calloc(uint64_to_sizet(size), sizeof(uint8_t)));
        if (logBuffer != M_NULLPTR)
        {
            cmdOpts.nsid    = NVME_ALL_NAMESPACES;
            cmdOpts.addr    = logBuffer;
            cmdOpts.dataLen = C_CAST(uint32_t, size);
            cmdOpts.lid     = logNum;
            if (nvme_Get_Log_Page(device, &cmdOpts) == SUCCESS)
            {
                if (mode == PULL_LOG_RAW_MODE)
                {
                    printf("Log Page %d Buffer:\n", logNum);
                    print_str("================================\n");
                    print_Data_Buffer(C_CAST(uint8_t*, logBuffer), C_CAST(uint32_t, size), true);
                    print_str("================================\n");
                }
                else if (mode == PULL_LOG_BIN_FILE_MODE)
                {
                    secureFileInfo* pLogFile = M_NULLPTR;
#define NVME_LOG_NAME_SIZE 16
                    DECLARE_ZERO_INIT_ARRAY(char, logName, NVME_LOG_NAME_SIZE);
                    if (0 > snprintf_err_handle(logName, NVME_LOG_NAME_SIZE, "LOG_PAGE_%d", logNum))
                    {
                        perror("Error formatting log file name for pulling NVMe log page!\n");
                        safe_free(&logBuffer);
                        return MEMORY_FAILURE;
                    }
                    if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                       device, &pLogFile, NAMING_SERIAL_NUMBER_DATE_TIME, M_NULLPTR, logName, "bin"))
                    {
                        if (SEC_FILE_SUCCESS != secure_Write_File(pLogFile, logBuffer, uint64_to_sizet(size),
                                                                  sizeof(uint8_t), uint64_to_sizet(size), M_NULLPTR))
                        {
                            print_str("Error writing log to file!\n");
                        }
                        secure_Flush_File(pLogFile);
                        if (SEC_FILE_SUCCESS != secure_Close_File(pLogFile))
                        {
                            print_str("Error closing file!\n");
                        }
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            printf("Created %s with Log Page %" PRId32 " Information\n", pLogFile->fullpath, logNum);
                        }
                    }
                    else
                    {
                        if (pLogFile != M_NULLPTR && pLogFile->error == SEC_FILE_INSECURE_PATH)
                        {
                            retStatus = INSECURE_PATH;
                        }
                        else
                        {
                            retStatus = FILE_OPEN_ERROR;
                        }
                    }
                    free_Secure_File_Info(&pLogFile);
                }
                else
                {
                    retStatus = BAD_PARAMETER;
                }
            }
            else
            {
                retStatus = NOT_SUPPORTED;
            }
            safe_free(&logBuffer);
        }
        else
        {
            retStatus = MEMORY_FAILURE;
        }
    }
    else
    {
        retStatus = NOT_SUPPORTED;
    }
    /*switch (logNum) {
        case NVME_LOG_SMART_ID:
            switch (print_SMART_Attributes(device, SMART_ATTR_OUTPUT_RAW))
            {
            case SUCCESS:
                //nothing to print here since if it was successful, the log will be printed to the screen
                break;
            default:
                retStatus = 3;
                break;
            }
            break;
        case NVME_LOG_ERROR_ID:
            switch (nvme_Print_ERROR_Log_Page(device, 0))
            {
            case SUCCESS:
                //nothing to print here since if it was successful, the log will be printed to the screen
                break;
            default:
                retStatus = 3;
                break;
            }
            break;
        case NVME_LOG_FW_SLOT_ID:
            switch (nvme_Print_FWSLOTS_Log_Page(device))
            {
            case SUCCESS:
                //nothing to print here since if it was successful, the log will be printed to the screen
                break;
            default:

                retStatus = 3;
                break;
            }
            break;
        case NVME_LOG_CMD_SPT_EFET_ID:
            switch (nvme_Print_CmdSptEfft_Log_Page(device))
            {
            case SUCCESS:
                //nothing to print here since if it was successful, the log will be printed to the screen
                break;
            default:
                retStatus = 3;
                break;
            }
            break;
        default:

            retStatus = 3;
            break;
    }*/
    return retStatus;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API eReturnValues print_Supported_SCSI_Error_History_Buffer_IDs(const tDevice* M_NONNULL device,
                                                                                   uint64_t                 flags)
{
    eReturnValues ret                   = NOT_SUPPORTED;
    uint32_t      errorHistorySize      = SCSI_ERROR_HISTORY_DIRECTORY_LEN;
    uint8_t*      errorHistoryDirectory = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(errorHistorySize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    M_USE_UNUSED(flags);
    bool rb16 = is_SCSI_Read_Buffer_16_Supported(device);
    if (errorHistoryDirectory != M_NULLPTR)
    {
        if ((rb16 && SUCCESS == scsi_Read_Buffer_16(device, 0x1C, 0, 0, 0, errorHistorySize, errorHistoryDirectory)) ||
            SUCCESS == scsi_Read_Buffer(device, 0x1C, 0, 0, errorHistorySize, errorHistoryDirectory))
        {
            ret = SUCCESS;
            DECLARE_ZERO_INIT_ARRAY(char, vendorIdentification, 9);
            uint8_t  version         = errorHistoryDirectory[1];
            uint16_t directoryLength = M_BytesTo2ByteValue(errorHistoryDirectory[30], errorHistoryDirectory[31]);
            if (0 != safe_memcpy(vendorIdentification, 9, errorHistoryDirectory, 8))
                M_UNLIKELY
                {
                    perror("Error copying vendor identification before printing");
                }
            if ((C_CAST(uint32_t, directoryLength) + (UINT32_C(32)) > errorHistorySize))
            {
                errorHistorySize = directoryLength + 32;
                // realloc and re-read
                uint8_t* temp =
                    M_REINTERPRET_CAST(uint8_t*, safe_realloc_aligned(errorHistoryDirectory, 0, errorHistorySize,
                                                                      get_Device_IO_Minimum_Alignment(device)));
                if (temp != M_NULLPTR)
                {
                    errorHistoryDirectory = temp;
                    if (0 != safe_memset(errorHistoryDirectory, errorHistorySize, 0, errorHistorySize))
                        M_UNLIKELY
                        {
                            perror("Error clearing error history directory after realloc");
                        }
                    scsi_Read_Buffer(device, 0x1C, 0, 0, errorHistorySize, errorHistoryDirectory);
                    directoryLength = M_BytesTo2ByteValue(errorHistoryDirectory[30], errorHistoryDirectory[31]);
                }
                else
                {
                    ret = MEMORY_FAILURE;
                    safe_free_aligned(&errorHistoryDirectory);
                    return ret;
                }
            }
            print_str("======Vendor Specific Error History Buffer IDs========\n");
            printf(" Vendor = %s\n", vendorIdentification);
            printf(" Version = %" PRIu8 "\n", version);
            print_str("    Buffer ID    :    Data Format    :    Size (Bytes)\n");
            // go through the directory in a loop
            for (uint32_t iter = UINT32_C(32); (iter + 8) <= (directoryLength + UINT32_C(32)) &&
                 (iter + 8) <= errorHistorySize;
                 iter += UINT32_C(8))
            {
#define DATA_FORMAT_STRING_LENGTH 17
                DECLARE_ZERO_INIT_ARRAY(char, dataFormatString, DATA_FORMAT_STRING_LENGTH);
                errno_t  error        = 0;
                uint8_t  bufferID     = errorHistoryDirectory[iter + 0];
                uint8_t  bufferFormat = errorHistoryDirectory[iter + 1];
                uint32_t maximumLengthAvailable =
                    M_BytesTo4ByteValue(errorHistoryDirectory[iter + 4], errorHistoryDirectory[iter + 5],
                                        errorHistoryDirectory[iter + 6], errorHistoryDirectory[iter + 7]);
                switch (bufferFormat)
                {
                case 0: // vendor specific data
                    error = safe_strcpy_no_overlap(dataFormatString, DATA_FORMAT_STRING_LENGTH, "Vendor Specific");
                    break;
                case 1: // current internal status parameter data
                    error = safe_strcpy_no_overlap(dataFormatString, DATA_FORMAT_STRING_LENGTH, "Current ISL");
                    break;
                case 2: // saved internal status parameter data
                    error = safe_strcpy_no_overlap(dataFormatString, DATA_FORMAT_STRING_LENGTH, "Saved ISL");
                    break;
                default: // unknown or reserved
                    error = safe_strcpy_no_overlap(dataFormatString, DATA_FORMAT_STRING_LENGTH, "Reserved");
                    break;
                }
                if (error != 0)
                {
                    perror("Error coping date format string for error history output!\n");
                }
                printf("  %3" PRIu8 " (%02" PRIX8 "h)      :  %-16s :    %" PRIu32 "\n", bufferID, bufferID,
                       dataFormatString, maximumLengthAvailable);
            }
        }
    }
    else
    {
        ret = MEMORY_FAILURE;
    }
    safe_free_aligned(&errorHistoryDirectory);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
M_NULL_TERM_STRING(6)
M_PARAM_RO(6)
static eReturnValues pull_Generic_ATA_Log(const tDevice* M_NONNULL device,
                                          uint8_t                  logNum,
                                          eLogPullMode             mode,
                                          const char* M_NULLABLE   filePath,
                                          uint32_t                 transferSizeBytes,
                                          char* M_NONNULL          logFileName)
{
    eReturnValues retStatus     = NOT_SUPPORTED;
    uint32_t      logSize       = UINT32_C(0);
    uint8_t*      genericLogBuf = M_NULLPTR;
    // First, setting up bools for GPL and SMART logging features based on drive capabilities
    bool gpl = device->drive_info.ata_Options.generalPurposeLoggingSupported;
    bool smart =
        (is_SMART_Enabled(device) &&
         ((is_ATA_Identify_Word_Valid_With_Bits_14_And_15(le16_to_host(device->drive_info.IdentifyData.ata.Word084)) &&
           le16_to_host(device->drive_info.IdentifyData.ata.Word084) & BIT0) ||
          (is_ATA_Identify_Word_Valid_With_Bits_14_And_15(le16_to_host(device->drive_info.IdentifyData.ata.Word087)) &&
           le16_to_host(device->drive_info.IdentifyData.ata.Word087) & BIT0)));
    // Now, using switch case to handle KNOWN logs from ATA spec. Only flipping certain logs as most every modern drive
    // uses GPL and most logs are GPL access now (but it wasn't always that way, and this works around some bugs in
    // drive firmware!!!)
    switch (logNum)
    {
    case ATA_LOG_SUMMARY_SMART_ERROR_LOG:
    case ATA_LOG_COMPREHENSIVE_SMART_ERROR_LOG:
    case ATA_LOG_SMART_SELF_TEST_LOG:
    case ATA_LOG_SELECTIVE_SELF_TEST_LOG:
        // All of these logs are specified as access with SMART read log only, so disabling GPL. All others should be
        // accessible with GPL when supported.
        gpl = false;
        break;
    default:
        break;
    }
    switch (mode)
    {
    case PULL_LOG_BIN_FILE_MODE:
        retStatus = get_ATA_Log(device, logNum, logFileName, "bin", gpl, smart, false, M_NULLPTR, 0, filePath,
                                transferSizeBytes, 0);
        break;
    case PULL_LOG_RAW_MODE:
        if (SUCCESS == get_ATA_Log_Size(device, logNum, &logSize, true, false))
        {
            genericLogBuf = M_REINTERPRET_CAST(
                uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
            if (genericLogBuf != M_NULLPTR)
            {
                retStatus = get_ATA_Log(device, logNum, M_NULLPTR, M_NULLPTR, true, false, true, genericLogBuf, logSize,
                                        M_NULLPTR, transferSizeBytes, 0);
                if (SUCCESS == retStatus)
                {
                    print_Data_Buffer(genericLogBuf, logSize, true);
                }
            }
            else
            {
                retStatus = MEMORY_FAILURE;
            }
        }
        break;
    default:
        break;
    }
    safe_free_aligned(&genericLogBuf);
    return retStatus;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
M_NULL_TERM_STRING(6)
M_PARAM_RO(6)
static eReturnValues pull_Generic_SCSI_Log(const tDevice* M_NONNULL device,
                                           uint8_t                  logNum,
                                           uint8_t                  subpage,
                                           eLogPullMode             mode,
                                           const char* M_NULLABLE   filePath,
                                           char* M_NONNULL          logFileName)
{
    eReturnValues retStatus     = NOT_SUPPORTED;
    uint32_t      logSize       = UINT32_C(0);
    uint8_t*      genericLogBuf = M_NULLPTR;
    switch (mode)
    {
    case PULL_LOG_BIN_FILE_MODE:
        retStatus = get_SCSI_Log(device, logNum, subpage, logFileName, "bin", false, M_NULLPTR, 0, filePath);
        break;
    case PULL_LOG_RAW_MODE:
        if (SUCCESS == get_SCSI_Log_Size(device, logNum, subpage, &logSize))
        {
            genericLogBuf = M_REINTERPRET_CAST(
                uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
            if (genericLogBuf != M_NULLPTR)
            {
                retStatus = get_SCSI_Log(device, logNum, subpage, M_NULLPTR, M_NULLPTR, true, genericLogBuf, logSize,
                                         M_NULLPTR);
                if (SUCCESS == retStatus)
                {
                    print_Data_Buffer(genericLogBuf, logSize, true);
                }
            }
            else
            {
                retStatus = MEMORY_FAILURE;
            }
        }
        break;
    default:
        break;
    }
    safe_free_aligned(&genericLogBuf);
    return retStatus;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(5)
M_PARAM_RO(5)
OPENSEA_OPERATIONS_API eReturnValues pull_Generic_Log(const tDevice* M_NONNULL device,
                                                      uint8_t                  logNum,
                                                      uint8_t                  subpage,
                                                      eLogPullMode             mode,
                                                      const char* M_NULLABLE   filePath,
                                                      uint32_t                 transferSizeBytes,
                                                      uint32_t                 logLengthOverride)
{
    eReturnValues retStatus = NOT_SUPPORTED;
#define GENERIC_LOG_FILE_NAME_LENGTH 20
#define LOG_NUMBER_POST_FIX_LENGTH   10
    DECLARE_ZERO_INIT_ARRAY(char, logFileName, GENERIC_LOG_FILE_NAME_LENGTH + LOG_NUMBER_POST_FIX_LENGTH);
    if (get_Device_DriveType(device) == SCSI_DRIVE && subpage != 0)
    {
        if (0 > snprintf_err_handle(logFileName, GENERIC_LOG_FILE_NAME_LENGTH + LOG_NUMBER_POST_FIX_LENGTH,
                                    "GENERIC_LOG-%u-%u", logNum, subpage))
        {
            perror("Error formatting log file name for generic log pull!");
            return MEMORY_FAILURE;
        }
    }
    else
    {
        if (0 > snprintf_err_handle(logFileName, GENERIC_LOG_FILE_NAME_LENGTH + LOG_NUMBER_POST_FIX_LENGTH,
                                    "GENERIC_LOG-%u", logNum))
        {
            perror("Error formatting log file name for generic log pull!");
            return MEMORY_FAILURE;
        }
    }
#ifdef _DEBUG
    printf("%s: Log to Pull %d, mode %d, device type %d\n", __FUNCTION__, logNum, C_CAST(uint8_t, mode),
           get_Device_DriveType(device));
#endif

    switch (get_Device_DriveType(device))
    {
    case ATA_DRIVE:
        retStatus = pull_Generic_ATA_Log(device, logNum, mode, filePath, transferSizeBytes, logFileName);
        break;
    case SCSI_DRIVE:
        retStatus = pull_Generic_SCSI_Log(device, logNum, subpage, mode, filePath, logFileName);
        break;
    case NVME_DRIVE:
        retStatus = pull_Supported_NVMe_Logs(device, logNum, mode, logLengthOverride);
        break;
    default:
        break;
    }
    return retStatus;
}

M_PARAM_RO(1)
M_PARAM_RO(1)
M_NULL_TERM_STRING(4)
M_PARAM_RO(4)
OPENSEA_OPERATIONS_API eReturnValues pull_Generic_Error_History(const tDevice* M_NONNULL device,
                                                                uint8_t                  bufferID,
                                                                eLogPullMode             mode,
                                                                const char* M_NULLABLE   filePath,
                                                                uint32_t                 transferSizeBytes)
{
    eReturnValues retStatus     = NOT_SUPPORTED;
    uint32_t      logSize       = UINT32_C(0);
    uint8_t*      genericLogBuf = M_NULLPTR;
#define ERROR_HISTORY_FILENAME_LENGTH 30
#define ERROR_HISTORY_POST_FIX_LENGTH 10
    DECLARE_ZERO_INIT_ARRAY(char, errorHistoryFileName, ERROR_HISTORY_FILENAME_LENGTH + ERROR_HISTORY_POST_FIX_LENGTH);
    if (0 > snprintf_err_handle(errorHistoryFileName, ERROR_HISTORY_FILENAME_LENGTH + ERROR_HISTORY_POST_FIX_LENGTH,
                                "GENERIC_ERROR_HISTORY-%" PRIu8, bufferID))
    {
        perror("Error formatting error history file name!");
        return MEMORY_FAILURE;
    }
    bool rb16 = is_SCSI_Read_Buffer_16_Supported(device);

    switch (mode)
    {
    case PULL_LOG_BIN_FILE_MODE:
        retStatus = get_SCSI_Error_History(device, bufferID, errorHistoryFileName, false, rb16, "bin", false, M_NULLPTR,
                                           0, filePath, transferSizeBytes, M_NULLPTR);
        break;
    case PULL_LOG_RAW_MODE:
        if (SUCCESS == get_SCSI_Error_History_Size(device, bufferID, &logSize, false, rb16))
        {
            genericLogBuf = M_REINTERPRET_CAST(
                uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
            if (genericLogBuf)
            {
                retStatus = get_SCSI_Error_History(device, bufferID, M_NULLPTR, false, rb16, M_NULLPTR, true,
                                                   genericLogBuf, logSize, M_NULLPTR, transferSizeBytes, M_NULLPTR);
                if (SUCCESS == retStatus)
                {
                    print_Data_Buffer(genericLogBuf, logSize, true);
                }
            }
            else
            {
                retStatus = MEMORY_FAILURE;
            }
        }
        break;
    default:
        break;
    }
    safe_free_aligned(&genericLogBuf);
    return retStatus;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues pull_FARM_LogPage(const tDevice* M_NONNULL device,
                                                       const char* M_NULLABLE   filePath,
                                                       uint32_t                 transferSizeBytes,
                                                       uint32_t                 issueFactory,
                                                       uint16_t                 logPage,
                                                       uint8_t                  logAddress,
                                                       eLogPullMode             mode,
                                                       eLogFileNamingConvention fileNameType)
{
    bool            fileOpened         = false;
    secureFileInfo* fp_log             = M_NULLPTR;
    eReturnValues   ret                = UNKNOWN;
    uint32_t        logXferSizeBytes   = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE);
    uint16_t        pagesToReadAtATime = UINT16_C(0);
    uint16_t        pagesToReadNow     = UINT16_C(1);
    uint16_t        currentPage        = UINT16_C(0);
    uint16_t        numberOfLogPages   = C_CAST(uint16_t, FARM_SUBLOGPAGE_LEN / LEGACY_DRIVE_SEC_SIZE);
    uint8_t*        logBuffer =
        M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned((TOTAL_CONSTITUENT_PAGES * LEGACY_DRIVE_SEC_SIZE), sizeof(uint8_t),
                                                         get_Device_IO_Minimum_Alignment(device)));
    DECLARE_ZERO_INIT_ARRAY(char, logType, OPENSEA_PATH_MAX);

    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        switch (mode)
        {
        case PULL_LOG_RAW_MODE:
        case PULL_LOG_PIPE_MODE:
        case PULL_LOG_ANALYZE_MODE:
            safe_free_aligned(&logBuffer);
            return NOT_SUPPORTED;
        case PULL_LOG_BIN_FILE_MODE:
        default:
            if (0 > snprintf_err_handle(logType, OPENSEA_PATH_MAX, "FARM_PAGE_%d", logPage))
            {
                perror("Error formatting FARM log name for saving the file!");
                safe_free_aligned(&logBuffer);
                return MEMORY_FAILURE;
            }
            if (logXferSizeBytes < ATA_LOG_PAGE_LEN_BYTES)
            {
                logXferSizeBytes = ATA_LOG_PAGE_LEN_BYTES;
            }
            if (transferSizeBytes > UINT32_C(0))
            {
                if (transferSizeBytes % ATA_LOG_PAGE_LEN_BYTES)
                {
                    safe_free_aligned(&logBuffer);
                    return BAD_PARAMETER;
                }
                logXferSizeBytes = transferSizeBytes;
            }
            pagesToReadAtATime = C_CAST(uint16_t, M_Min(logXferSizeBytes / ATA_LOG_PAGE_LEN_BYTES, UINT16_MAX));
            if (pagesToReadAtATime == 0)
            {
                if (VERBOSITY_QUIET < device->deviceVerbosity)
                {
                    print_str("The requested transfer size is below the 512B minimum log page size!\n");
                }
                safe_free_aligned(&logBuffer);
                return BAD_PARAMETER;
            }

            for (currentPage = 0; currentPage < numberOfLogPages; currentPage += pagesToReadNow)
            {
                pagesToReadNow = C_CAST(uint16_t, M_Min(numberOfLogPages - currentPage, pagesToReadAtATime));
                if (SUCCESS ==
                    send_ATA_Read_Log_Ext_Cmd(device, logAddress,
                                              C_CAST(uint16_t, (logPage * TOTAL_CONSTITUENT_PAGES) + currentPage),
                                              &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                              M_STATIC_CAST(uint32_t, pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE,
                                              M_STATIC_CAST(uint16_t, issueFactory)))
                {
                    if (!fileOpened)
                    {
                        if (SUCCESS == create_And_Open_Secure_Binary_Device_Log_File_Dev_EZ(
                                           device, &fp_log, fileNameType, filePath,
                                                                              logType, "bin"))
                        {
                            fileOpened = true;
                        }
                        else
                        {
                            if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                            {
                                ret = INSECURE_PATH;
                            }
                            else
                            {
                                ret = FILE_OPEN_ERROR;
                            }
                            safe_free_aligned(&logBuffer);
                            free_Secure_File_Info(&fp_log);
                            return ret;
                        }
                    }
                    if (fileOpened)
                    {
                        // write the page to a file
                        if (SEC_FILE_SUCCESS !=
                            secure_Write_File(fp_log, &logBuffer[uint16_to_sizet(currentPage) * LEGACY_DRIVE_SEC_SIZE],
                                              (TOTAL_CONSTITUENT_PAGES * LEGACY_DRIVE_SEC_SIZE), sizeof(uint8_t),
                                              (uint16_to_sizet(pagesToReadNow) * LEGACY_DRIVE_SEC_SIZE), M_NULLPTR))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error writing vpd data to a file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }
                            fileOpened = false;
                            safe_free_aligned(&logBuffer);
                            free_Secure_File_Info(&fp_log);
                            return ERROR_WRITING_FILE;
                        }
                        ret = SUCCESS;
                    }
                }
                else
                {
                    ret = FAILURE;
                    break;
                }
            }

            break;
        }
    }
    else
    {
        ret = NOT_SUPPORTED;
    }

    if (fileOpened)
    {
        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
        {
            print_str("Error closing file!\n");
        }
        fileOpened = false;
    }
    free_Secure_File_Info(&fp_log);
    safe_free_aligned(&logBuffer);
    return ret;
}

M_PARAM_RO(1)
M_NULL_TERM_STRING(2)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API eReturnValues pull_FARM_Log(const tDevice* M_NONNULL device,
                                                   const char* M_NULLABLE   filePath,
                                                   uint32_t                 transferSizeBytes,
                                                   uint32_t                 issueFactory,
                                                   uint8_t                  logAddress,
                                                   eLogPullMode             mode,
                                                   eLogFileNamingConvention fileNameType)
{
    eReturnValues ret           = UNKNOWN;
    uint32_t      logSize       = UINT32_C(0);
    uint8_t*      genericLogBuf = M_NULLPTR;
    const char*   logName       = M_NULLPTR;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        switch (logAddress)
        {
        case SEAGATE_ATA_LOG_FARM_TIME_SERIES:
            ret = get_ATA_Log_Size(device, logAddress, &logSize, true, false);
            if (ret == SUCCESS && logSize > 0)
            {
                genericLogBuf = C_CAST(
                    uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
            }
            else
            {
                return NOT_SUPPORTED;
            }

            if (genericLogBuf)
            {
                if (issueFactory == 2)
                {
                    ret = get_ATA_Log(device, logAddress, M_NULLPTR, M_NULLPTR, true, false, true, genericLogBuf,
                                      logSize, M_NULLPTR, transferSizeBytes, SEAGATE_FARM_TIME_SERIES_FLASH);
                }
                else if (issueFactory == 3)
                {
                    ret = get_ATA_Log(device, logAddress, M_NULLPTR, M_NULLPTR, true, false, true, genericLogBuf,
                                      logSize, M_NULLPTR, transferSizeBytes, SEAGATE_FARM_TIME_SERIES_WLTR);
                }
                else if (issueFactory == 4)
                {
                    ret = get_ATA_Log(device, logAddress, M_NULLPTR, M_NULLPTR, true, false, true, genericLogBuf,
                                      logSize, M_NULLPTR, transferSizeBytes, SEAGATE_FARM_TIME_SERIES_NEURAL_NW);
                }
                else
                {
                    ret = get_ATA_Log(device, logAddress, M_NULLPTR, M_NULLPTR, true, false, true, genericLogBuf,
                                      logSize, M_NULLPTR, transferSizeBytes, SEAGATE_FARM_TIME_SERIES_DISC);
                }
            }
            else
            {
                ret = MEMORY_FAILURE;
            }

            switch (mode)
            {
            case PULL_LOG_PIPE_MODE:
            case PULL_LOG_RAW_MODE:
                if (SUCCESS == ret)
                {
                    if (mode == PULL_LOG_PIPE_MODE)
                    {
                        print_Pipe_Data(genericLogBuf, logSize);
                    }
                    else
                    {
                        print_Data_Buffer(genericLogBuf, logSize, true);
                    }
                }
                break;

            case PULL_LOG_BIN_FILE_MODE:
            default:
                // FARM pull time series subpages
                // 1 (feature register 0) - Default: Report all FARM frames from disc (~250ms) (SATA only)
                // 2 (feature register 1) - Report all FARM data (~250ms)(SATA only)
                // 3 (feature register 2) - Return WLTR data (SATA only)
                // 4 (feature register 3) - Return Neural N/W data (SATA only)
                if (issueFactory == 2)
                {
                    logName = "FARM_TIME_SERIES_FLASH";
                }
                else if (issueFactory == 3)
                {
                    logName = "FARM_WLTR";
                }
                else if (issueFactory == 4)
                {
                    logName = "FARM_NEURAL_NW";
                }
                else
                {
                    logName = "FARM_TIME_SERIES_DISC";
                }

                if (ret == SUCCESS)
                {
                    secureFileInfo* fp_log = M_NULLPTR;
                    if (SUCCESS ==
                        create_And_Open_Secure_Log_File_Dev_EZ(device, &fp_log, fileNameType, filePath, logName, "bin"))
                    {
                        if (SEC_FILE_SUCCESS !=
                            secure_Write_File(fp_log, genericLogBuf, logSize, sizeof(uint8_t), logSize, M_NULLPTR))
                        {
                            if (device->deviceVerbosity > VERBOSITY_QUIET)
                            {
                                perror("Error writing data to a file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }
                            free_Secure_File_Info(&fp_log);
                            safe_free_aligned(&genericLogBuf);
                            return ERROR_WRITING_FILE;
                        }
                        if (SEC_FILE_SUCCESS != secure_Flush_File(fp_log))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error flushing data!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }

                            free_Secure_File_Info(&fp_log);
                            safe_free_aligned(&genericLogBuf);
                            return ERROR_WRITING_FILE;
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }
                        if (device->deviceVerbosity > VERBOSITY_QUIET)
                        {
                            print_str("\n");
                            printf("Binary log saved to: %s\n", fp_log->fullpath);
                        }
                    }
                    else
                    {
                        if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                        {
                            ret = INSECURE_PATH;
                        }
                        else
                        {
                            ret = FILE_OPEN_ERROR;
                        }
                        free_Secure_File_Info(&fp_log);
                        safe_free_aligned(&genericLogBuf);
                        return ret;
                    }
                }
                break;
            }
            break;

        default:
            ret = get_ATA_Log_Size(device, logAddress, &logSize, true, false);
            if (ret == SUCCESS && logSize > 0)
            {
                genericLogBuf = C_CAST(
                    uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
            }
            else
            {
                return NOT_SUPPORTED;
            }

            if (genericLogBuf)
            {
                if (issueFactory == 1)
                {
                    ret = get_ATA_Log(device, SEAGATE_ATA_LOG_FIELD_ACCESSIBLE_RELIABILITY_METRICS, M_NULLPTR,
                                      M_NULLPTR, true, false, true, genericLogBuf, logSize, M_NULLPTR,
                                      transferSizeBytes, SEAGATE_FARM_GENERATE_NEW_AND_SAVE);
                }
                else if (issueFactory == 2)
                {
                    ret = get_ATA_Log(device, SEAGATE_ATA_LOG_FIELD_ACCESSIBLE_RELIABILITY_METRICS, M_NULLPTR,
                                      M_NULLPTR, true, false, true, genericLogBuf, logSize, M_NULLPTR,
                                      transferSizeBytes, SEAGATE_FARM_REPORT_SAVED);
                }
                else if (issueFactory == 3)
                {
                    ret = get_ATA_Log(device, SEAGATE_ATA_LOG_FIELD_ACCESSIBLE_RELIABILITY_METRICS, M_NULLPTR,
                                      M_NULLPTR, true, false, true, genericLogBuf, logSize, M_NULLPTR,
                                      transferSizeBytes, SEAGATE_FARM_REPORT_FACTORY_DATA);
                }
                else
                {
                    ret = get_ATA_Log(device, SEAGATE_ATA_LOG_FIELD_ACCESSIBLE_RELIABILITY_METRICS, M_NULLPTR,
                                      M_NULLPTR, true, false, true, genericLogBuf, logSize, M_NULLPTR,
                                      transferSizeBytes, SEAGATE_FARM_CURRENT);
                }
            }
            else
            {
                ret = MEMORY_FAILURE;
            }

            switch (mode)
            {
            case PULL_LOG_PIPE_MODE:
            case PULL_LOG_RAW_MODE:
                // FARM pull Factory subpages
                // 0 - Default: Generate and report new FARM data but do not save to disc (~7ms) (SATA only)
                // 1 - Generate and report new FARM data and save to disc(~45ms)(SATA only)
                // 2 - Report previous FARM data from disc(~20ms)(SATA only)
                // 3 - Report FARM factory data from disc(~20ms)(SATA only)
                if (SUCCESS == ret)
                {
                    if (mode == PULL_LOG_PIPE_MODE)
                    {
                        print_Pipe_Data(genericLogBuf, logSize);
                    }
                    else
                    {
                        print_Data_Buffer(genericLogBuf, logSize, true);
                    }
                }
                break;

            case PULL_LOG_BIN_FILE_MODE:
            default:
                // FARM pull Factory subpages
                // 0 - Default: Generate and report new FARM data but do not save to disc (~7ms) (SATA only)
                // 1 - Generate and report new FARM data and save to disc(~45ms)(SATA only)
                // 2 - Report previous FARM data from disc(~20ms)(SATA only)
                // 3 - Report FARM factory data from disc(~20ms)(SATA only)
                if (issueFactory == 1)
                {
                    logName = "P_AND_S_FARM";
                }
                else if (issueFactory == 2)
                {
                    logName = "PREVIOUS_FARM";
                }
                else if (issueFactory == 3)
                {
                    logName = "FACTORY_FARM";
                }
                else
                {
                    logName = "FARM";
                }

                if (ret == SUCCESS)
                {
                    secureFileInfo* fp_log = M_NULLPTR;
                    if (SUCCESS ==
                        create_And_Open_Secure_Log_File_Dev_EZ(device, &fp_log, fileNameType, filePath, logName, "bin"))
                    {
                        if (SEC_FILE_SUCCESS !=
                            secure_Write_File(fp_log, genericLogBuf, logSize, sizeof(uint8_t), logSize, M_NULLPTR))
                        {
                            if (device->deviceVerbosity > VERBOSITY_QUIET)
                            {
                                perror("Error writing data to a file!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }
                            free_Secure_File_Info(&fp_log);
                            safe_free_aligned(&genericLogBuf);
                            return ERROR_WRITING_FILE;
                        }
                        if (SEC_FILE_SUCCESS != secure_Flush_File(fp_log))
                        {
                            if (VERBOSITY_QUIET < device->deviceVerbosity)
                            {
                                perror("Error flushing data!\n");
                            }
                            if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                            {
                                print_str("Error closing file!\n");
                            }

                            free_Secure_File_Info(&fp_log);
                            safe_free_aligned(&genericLogBuf);
                            return ERROR_WRITING_FILE;
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }
                        if (device->deviceVerbosity > VERBOSITY_QUIET)
                        {
                            print_str("\n");
                            printf("Binary log saved to: %s\n", fp_log->fullpath);
                        }
                    }
                    else
                    {
                        if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                        {
                            ret = INSECURE_PATH;
                        }
                        else
                        {
                            ret = FILE_OPEN_ERROR;
                        }
                        free_Secure_File_Info(&fp_log);
                        safe_free_aligned(&genericLogBuf);
                        return ret;
                    }
                }
            }
        }
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        if (issueFactory == 1 || issueFactory == 2 || issueFactory == 3)
        {
            uint8_t startSubPage                = SEAGATE_FARM_SP_TIME_SERIES_START;
            uint8_t farmTimeSeriesTotalSubPages = 1;
            // 0x10 – 0x1F(Default) : Time Series Frames(16) : Most recent frame first
            if (issueFactory == 1)
            {
                startSubPage                = SEAGATE_FARM_SP_TIME_SERIES_START;
                farmTimeSeriesTotalSubPages = (SEAGATE_FARM_SP_TIME_SERIES_END - SEAGATE_FARM_SP_TIME_SERIES_START) + 1;
            }
            // 0xC0 – 0xC1 : Long Term Save Frames(2) : Most recent frame first
            else if (issueFactory == 2)
            {
                startSubPage                = SEAGATE_FARM_SP_TIME_SERIES_ADD1;
                farmTimeSeriesTotalSubPages = (SEAGATE_FARM_SP_TIME_SERIES_ADD2 - SEAGATE_FARM_SP_TIME_SERIES_ADD1) + 1;
            }
            // 0xC2 – 0xC7: Sticky Frames (6 or 10): Fixed Subpage code for each frame type
            else if (issueFactory == 3)
            {
                startSubPage                = SEAGATE_FARM_SP_STICKY_START;
                farmTimeSeriesTotalSubPages = (SEAGATE_FARM_SP_STICKY_END - SEAGATE_FARM_SP_STICKY_START) + 1;
            }
            if (SUCCESS == get_SCSI_Log_Size(device, SEAGATE_LP_FARM, startSubPage, &logSize))
            {
                genericLogBuf =
                    C_CAST(uint8_t*, safe_calloc_aligned(logSize * farmTimeSeriesTotalSubPages, sizeof(uint8_t),
                                                         get_Device_IO_Minimum_Alignment(device)));
                if (genericLogBuf)
                {
                    uint8_t subPageIndex = 0;
                    for (; (subPageIndex < farmTimeSeriesTotalSubPages) && (ret != FAILURE); subPageIndex++)
                    {
                        ret = get_SCSI_Log(device, SEAGATE_LP_FARM, startSubPage + subPageIndex, M_NULLPTR, M_NULLPTR,
                                           true, genericLogBuf + (subPageIndex * logSize), logSize, M_NULLPTR);
                    }
                    logSize = subPageIndex * logSize;
                }
                else
                {
                    return MEMORY_FAILURE;
                }
            }
            else
            {
                return NOT_SUPPORTED;
            }
        }
        else if (issueFactory == 4)
        {
            if (SUCCESS == get_SCSI_Log_Size(device, SEAGATE_LP_FARM, SEAGATE_FARM_SP_FACTORY, &logSize))
            {
                genericLogBuf = C_CAST(
                    uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
                if (genericLogBuf)
                {
                    ret = get_SCSI_Log(device, SEAGATE_LP_FARM, SEAGATE_FARM_SP_FACTORY, M_NULLPTR, M_NULLPTR, true,
                                       genericLogBuf, logSize, M_NULLPTR);
                }
                else
                {
                    return MEMORY_FAILURE;
                }
            }
            else
            {
                return NOT_SUPPORTED;
            }
        }
        else
        {
            if (SUCCESS == get_SCSI_Log_Size(device, SEAGATE_LP_FARM, SEAGATE_FARM_SP_FACTORY, &logSize))
            {
                genericLogBuf = C_CAST(
                    uint8_t*, safe_calloc_aligned(logSize, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
                if (genericLogBuf)
                {
                    ret = get_SCSI_Log(device, SEAGATE_LP_FARM, SEAGATE_FARM_SP_CURRENT, M_NULLPTR, M_NULLPTR, true,
                                       genericLogBuf, logSize, M_NULLPTR);
                }
                else
                {
                    return MEMORY_FAILURE;
                }
            }
            else
            {
                return NOT_SUPPORTED;
            }
        }

        switch (mode)
        {
        case PULL_LOG_PIPE_MODE:
        case PULL_LOG_RAW_MODE:
            // FARM pull Factory subpages
            // 0 - Default: Generate and report new FARM data but do not save to disc (~7ms) (SATA only)
            // 4 - factory subpage (SAS only)
            if (SUCCESS == ret)
            {
                if (mode == PULL_LOG_PIPE_MODE)
                {
                    print_Pipe_Data(genericLogBuf, logSize);
                }
                else
                {
                    print_Data_Buffer(genericLogBuf, logSize, true);
                }
            }
            break;

        case PULL_LOG_BIN_FILE_MODE:
        default:
            // FARM pull Factory subpages
            // 0 - Default: Generate and report new FARM data but do not save to disc (~7ms) (SATA only)
            // 4 - factory subpage (SAS only)
            if (issueFactory == 4)
            {
                logName = "FACTORY_FARM";
            }
            else
            {
                logName = "FARM";
            }

            if (ret == SUCCESS)
            {
                secureFileInfo* fp_log = M_NULLPTR;
                size_t          returnedPageLength =
                    M_BytesTo2ByteValue(genericLogBuf[2], genericLogBuf[3]) + LOG_PAGE_HEADER_LENGTH;
                if (issueFactory < 4)
                {
                    returnedPageLength = logSize;
                }

                if (SUCCESS ==
                    create_And_Open_Secure_Log_File_Dev_EZ(device, &fp_log, fileNameType, filePath, logName, "bin"))
                {
                    // write the log to a file
                    if (SEC_FILE_SUCCESS != secure_Write_File(fp_log, genericLogBuf, logSize, sizeof(uint8_t),
                                                              M_Min(logSize, returnedPageLength), M_NULLPTR))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error writing to a file!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }

                        free_Secure_File_Info(&fp_log);
                        safe_free_aligned(&genericLogBuf);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Flush_File(fp_log))
                    {
                        if (VERBOSITY_QUIET < device->deviceVerbosity)
                        {
                            perror("Error flushing data!\n");
                        }
                        if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                        {
                            print_str("Error closing file!\n");
                        }

                        free_Secure_File_Info(&fp_log);
                        safe_free_aligned(&genericLogBuf);
                        return ERROR_WRITING_FILE;
                    }
                    if (SEC_FILE_SUCCESS != secure_Close_File(fp_log))
                    {
                        print_str("Error closing file!\n");
                    }
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str("\n");
                        printf("Binary log saved to: %s\n", fp_log->fullpath);
                    }
                }
                else
                {
                    if (fp_log != M_NULLPTR && fp_log->error == SEC_FILE_INSECURE_PATH)
                    {
                        ret = INSECURE_PATH;
                    }
                    else
                    {
                        ret = FILE_OPEN_ERROR;
                    }
                    safe_free_aligned(&genericLogBuf);
                    free_Secure_File_Info(&fp_log);
                    return ret;
                }
            }
            break;
        }
    }
    else
    {
        ret = NOT_SUPPORTED;
    }

    safe_free_aligned(&genericLogBuf);
    return ret;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API bool is_FARM_Log_Supported(const tDevice* M_NONNULL device)
{
    bool     supported = false;
    uint32_t logSize   = UINT32_C(0);
#ifdef _DEBUG
    printf("%s -->\n", __FUNCTION__);
#endif
    // NOLINTBEGIN(bugprone-branch-clone)
    // Disabling clang-tidy for readability
    if ((get_Device_DriveType(device) == ATA_DRIVE) &&
        (get_ATA_Log_Size(device, 0xA6, &logSize, true, false) == SUCCESS))
    {
        supported = true;
    }
    else if ((get_Device_DriveType(device) == SCSI_DRIVE) &&
             (get_SCSI_Log_Size(device, 0x3D, 0x03, &logSize) == SUCCESS))
    {
        supported = true;
    }
    // NOLINTEND(bugprone-branch-clone)
    // else currently not supported on NVMe.
#ifdef _DEBUG
    printf("%s <-- (%d)\n", __FUNCTION__, supported);
#endif

    return supported;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API bool is_Factory_FARM_Log_Supported(const tDevice* M_NONNULL device)
{
    bool     supported = false;
    uint32_t logSize   = UINT32_C(0);
#ifdef _DEBUG
    printf("%s -->\n", __FUNCTION__);
#endif

    if ((get_Device_DriveType(device) == SCSI_DRIVE) && (get_SCSI_Log_Size(device, 0x3D, 0x04, &logSize) == SUCCESS))
    {
        supported = true;
    }

#ifdef _DEBUG
    printf("%s <-- (%d)\n", __FUNCTION__, supported);
#endif

    return supported;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API bool is_FARM_Time_Series_Log_Supported(const tDevice* M_NONNULL device)
{
    bool     supported = false;
    uint32_t logSize   = UINT32_C(0);
#ifdef _DEBUG
    printf("%s -->\n", __FUNCTION__);
#endif

    // NOLINTBEGIN(bugprone-branch-clone)
    // Disabling clang-tidy for readability
    if ((get_Device_DriveType(device) == ATA_DRIVE) &&
        (get_ATA_Log_Size(device, 0xC6, &logSize, true, false) == SUCCESS))
    {
        supported = true;
    }
    else if ((get_Device_DriveType(device) == SCSI_DRIVE) &&
             (get_SCSI_Log_Size(device, 0x3D, 0x10, &logSize) == SUCCESS))
    {
        supported = true;
    }
    // NOLINTEND(bugprone-branch-clone)
    // else currently not supported on  NVMe.
#ifdef _DEBUG
    printf("%s <-- (%d)\n", __FUNCTION__, supported);
#endif

    return supported;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API bool is_FARM_Sticky_Log_Supported(const tDevice* M_NONNULL device)
{
    bool     supported = false;
    uint32_t logSize   = UINT32_C(0);
#ifdef _DEBUG
    printf("%s -->\n", __FUNCTION__);
#endif

    if ((get_Device_DriveType(device) == SCSI_DRIVE) && (get_SCSI_Log_Size(device, 0x3D, 0xC2, &logSize) == SUCCESS))
    {
        supported = true;
    }

#ifdef _DEBUG
    printf("%s <-- (%d)\n", __FUNCTION__, supported);
#endif

    return supported;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API bool is_FARM_Long_Saved_Log_Supported(const tDevice* M_NONNULL device)
{
    bool     supported = false;
    uint32_t logSize   = UINT32_C(0);
#ifdef _DEBUG
    printf("%s -->\n", __FUNCTION__);
#endif

    if ((get_Device_DriveType(device) == SCSI_DRIVE) && (get_SCSI_Log_Size(device, 0x3D, 0xC0, &logSize) == SUCCESS))
    {
        supported = true;
    }

#ifdef _DEBUG
    printf("%s <-- (%d)\n", __FUNCTION__, supported);
#endif

    return supported;
}
