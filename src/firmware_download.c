// SPDX-License-Identifier: MPL-2.0

//! \file firmware_download.c
//! \brief Implements functions for performing firmware downloads to drives
//! \copyright
//! Do NOT modify or remove this copyright and license
//!
//! Copyright (c) 2012-2026 Seagate Technology LLC and/or its Affiliates, All Rights Reserved
//!
//! This software is subject to the terms of the Mozilla Public License, v. 2.0.
//! If a copy of the MPL was not distributed with this file, You can obtain one at http://mozilla.org/MPL/2.0/.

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
#include "type_conversion.h"
#if defined(_WIN32)
#    include "windows_version_detect.h" //for Windows API checks
#endif

#include "firmware_download.h"
#include "logs.h"
#include "operations_Common.h"
#include "platform_helper.h"
#include "power_control.h"
#include "scsi_helper_func.h"

// In order to be able to validate the data on any CPU, we don't want to hardcode any lengths in case things get packed
// or aligned differently. So define each struct version here internally so we can do sizeof(v1), etc to check it. Each
// time the structure changes, add a new one that we can use to verify size, version, length, etc

#define FIRMWARE_UPDATE_DATA_VERSION_V1 1

//! \brief The input structure for the \a firmware_Download function, as of version 1.
//! \details This internal copy exists only so the size and version of a caller-supplied
//! structure can be validated on any CPU. Fields added in later versions are marked with
//! \since tags on the copies for those versions.
//! \note Do not use directly. The current public structure (V4) is defined in
//! firmware_download.h.
typedef struct s_firmwareUpdateDataV1
{
    size_t        size; //!< set to sizeof(firmwareUpdateData)
    uint32_t      version; //!< set to FIRMWARE_UPDATE_DATA_VERSION
    eDownloadMode dlMode; //!< The download mode to use for the firmware update. V1/V2 structures
                          //!< use the legacy eDownloadMode enum, which is translated to
                          //!< eFirmwareUpdateMode before processing.
    uint16_t      segmentSize; //!< \deprecated Size of segments to use when doing segmented,
                          //!< in 512B blocks. If 0, the transfer size will be auto-selected
                          //!< from the supported modes. Recommend \a segmentSizeBytes (V4)
                          //!< instead.
    uint8_t*      firmwareFileMem; //!< pointer to the firmware file read into memory to send
                                   //!< to the drive.
    uint32_t firmwareMemoryLength; //!< length of the memory the firmware file was read into.
                                   //!< This should be a multiple of the drive's reported
                                   //!< offset boundary. Typically 512 or 4K bytes.
    uint64_t avgSegmentDlTime; //!< stores the average segment time for the download on completion
    uint64_t activateFWTime; //!< stores the amount of time it took to issue the last segment
                             //!< and activate the new code (on segmented). On deferred this
                             //!< is only the time to activate.
    union
    {
        uint8_t firmwareSlot; //!< NVMe firmware slot to update to. 0 means the device
                              //!< will select the slot.
        uint8_t bufferID;     //!< SCSI bufferID to specify during the update. Typically
                              //!< set to 0 unless updating a translated NVMe device.
    };
    bool existingFirmwareImage; //!< set to true means you are activating an existing
                                //!< firmware image in the specified slot. NVMe only.
    bool ignoreStatusOfFinalSegment; //!< This is a legacy compatibility option. Some
                                     //!< old drives do not return status on the last
                                     //!< segment, but the download is successful and this
                                     //!< ignores the failing status from the OS and reports
                                     //!< SUCCESS when set to true.
} firmwareUpdateDataV1;

#define FIRMWARE_UPDATE_DATA_VERSION_V2 2

//! \brief The input structure for the \a firmware_Download function, as of version 2.
//! \details This internal copy exists only so the size and version of a caller-supplied structure
//! can be validated on any CPU. Fields added in this version are marked with \since V2. V1 used the
//! legacy eDownloadMode enum for \a dlMode, translated to eFirmwareUpdateMode before processing.
//! \note Do not use directly. The current public structure (V4) is defined in firmware_download.h.
typedef struct s_firmwareUpdateDataV2
{
    size_t        size; //!< set to sizeof(firmwareUpdateData)
    uint32_t      version; //!< set to FIRMWARE_UPDATE_DATA_VERSION
    eDownloadMode dlMode; //!< The download mode to use for the firmware update. V1/V2 structures
                          //!< use the legacy eDownloadMode enum, which is translated to
                          //!< eFirmwareUpdateMode before processing.
    uint16_t      segmentSize; //!< \deprecated Size of segments to use when doing segmented,
                          //!< in 512B blocks. If 0, the transfer size will be auto-selected
                          //!< from the supported modes. Recommend \a segmentSizeBytes (V4)
                          //!< instead.
    uint8_t*      firmwareFileMem; //!< pointer to the firmware file read into memory to send
                                   //!< to the drive.
    uint32_t firmwareMemoryLength; //!< length of the memory the firmware file was read into.
                                   //!< This should be a multiple of the drive's reported
                                   //!< offset boundary. Typically 512 or 4K bytes.
    uint64_t avgSegmentDlTime; //!< stores the average segment time for the download on completion
    uint64_t activateFWTime; //!< stores the amount of time it took to issue the last segment
                             //!< and activate the new code (on segmented). On deferred this
                             //!< is only the time to activate.
    union
    {
        uint8_t firmwareSlot; //!< NVMe firmware slot to update to. 0 means the device
                              //!< will select the slot.
        uint8_t bufferID;     //!< SCSI bufferID to specify during the update. Typically
                              //!< set to 0 unless updating a translated NVMe device.
    };
    bool existingFirmwareImage; //!< set to true means you are activating an existing
                                //!< firmware image in the specified slot. NVMe only.
    bool ignoreStatusOfFinalSegment; //!< This is a legacy compatibility option. Some
                                     //!< old drives do not return status on the last
                                     //!< segment, but the download is successful and this
                                     //!< ignores the failing status from the OS and reports
                                     //!< SUCCESS when set to true.
    bool forceCommitActionValid; //!< NVMe only. Set to true when \a forceCommitAction is to
                                 //!< be used to override behavior. \since V2
    uint8_t forceCommitAction; //!< NVMe only. forceCommitActionValid must be true to use this.
                               //!< \since V2
    bool disableResetAfterCommit; //!< NVMe only. Set to true to prevent this software from
                                  //!< performing a reset after the commit. \since V2
} firmwareUpdateDataV2;

#define FIRMWARE_UPDATE_DATA_VERSION_V3 3

//! \brief The input structure for the \a firmware_Download function, as of version 3.
//! \details This internal copy exists only so the size and version of a caller-supplied structure
//! can be validated on any CPU. Same field layout as V2.
//! \since V3 The \a dlMode field changed from the legacy eDownloadMode enum to eFirmwareUpdateMode
//!            (same values; older structures are still translated).
//! \note Do not use directly. The current public structure (V4) is defined in firmware_download.h.
typedef struct s_firmwareUpdateDataV3
{
    size_t              size; //!< set to sizeof(firmwareUpdateData)
    uint32_t            version; //!< set to FIRMWARE_UPDATE_DATA_VERSION
    eFirmwareUpdateMode dlMode; //!< The download mode to use for the firmware update. \since V3
                                //!< (V1/V2 used the legacy eDownloadMode enum, translated
                                //!< before processing.)
    uint16_t            segmentSize; //!< \deprecated Size of segments to use when doing
                                //!< segmented, in 512B blocks. If 0, the transfer size will
                                //!< be auto-selected from the supported modes. Recommend \a
                                //!< segmentSizeBytes (V4) instead.
    uint8_t*            firmwareFileMem; //!< pointer to the firmware file read into memory
                                          //!< to send to the drive.
    uint32_t firmwareMemoryLength; //!< length of the memory the firmware file was read into.
                                   //!< This should be a multiple of the drive's reported
                                   //!< offset boundary. Typically 512 or 4K bytes.
    uint64_t avgSegmentDlTime; //!< stores the average segment time for the download on completion
    uint64_t activateFWTime; //!< stores the amount of time it took to issue the last segment
                             //!< and activate the new code (on segmented). On deferred this
                             //!< is only the time to activate.
    union
    {
        uint8_t firmwareSlot; //!< NVMe firmware slot to update to. 0 means the device will
                              //!< select the slot.
        uint8_t bufferID;     //!< SCSI bufferID to specify during the update. Typically set
                              //!< to 0 unless updating a translated NVMe device.
    };
    bool existingFirmwareImage; //!< set to true means you are activating an existing
                                //!< firmware image in the specified slot. NVMe only.
    bool ignoreStatusOfFinalSegment; //!< This is a legacy compatibility option. Some old
                                     //!< drives do not return status on the last segment,
                                     //!< but the download is successful and this ignores the
                                     //!< failing status from the OS and reports SUCCESS when
                                     //!< set to true.
    bool forceCommitActionValid; //!< NVMe only. Set to true when \a forceCommitAction is to
                                 //!< be used to override behavior. \since V2
    uint8_t forceCommitAction; //!< NVMe only. forceCommitActionValid must be true to use
                               //!< this. \since V2
    bool disableResetAfterCommit; //!< NVMe only. Set to true to prevent this software from
                                  //!< performing a reset after the commit. \since V2
} firmwareUpdateDataV3;

#define FIRMWARE_UPDATE_DATA_VERSION_V4 4

//! \brief The input structure for the \a firmware_Download function, as of version 4 (current).
//! \details This internal copy exists only so the size of a caller-supplied structure can be
//! validated on any CPU. It must mirror the public firmwareUpdateData in firmware_download.h field
//! for field. Do not change one without the other.
//! \since V4 Added the \a segmentSizeBytes field (byte-valued segment/transfer size).
//! \note Do not use directly. Use the public firmwareUpdateData from firmware_download.h.
typedef struct s_firmwareUpdateDataV4
{
    size_t              size; //!< set to sizeof(firmwareUpdateData)
    uint32_t            version; //!< set to FIRMWARE_UPDATE_DATA_VERSION
    eFirmwareUpdateMode dlMode; //!< The download mode to use for the firmware update.
    uint16_t            segmentSize; //!< \deprecated Size of segments to use when doing segmented,
                                //!< in 512B blocks. If 0, the transfer size will be auto-selected
                                //!< from the supported modes. Recommend using \a segmentSizeBytes
                                //!< instead.
    uint8_t*            firmwareFileMem; //!< pointer to the firmware file read into memory to send to the drive.
    uint32_t firmwareMemoryLength; //!< length of the memory the firmware file was read into. This should
                                   //!< be a multiple of the drive's reported offset boundary. Typically
                                   //!< 512 or 4K bytes.
    uint64_t avgSegmentDlTime; //!< stores the average segment time for the download on completion
    uint64_t activateFWTime; //!< stores the amount of time it took to issue the last segment and activate
                             //!< the new code (on segmented). On deferred this is only the time to
                             //!< activate.
    union
    {
        uint8_t firmwareSlot; //!< NVMe firmware slot to update to. 0 means the device will select the
                              //!< slot. Value must be within the number of supported firmware slots
                              //!< on the device.
        uint8_t bufferID;     //!< SCSI bufferID to specify during the update. Typically set to 0
                              //!< unless specifying a firmware on a translated NVMe device.
    };
    bool existingFirmwareImage; //!< set to true means you are activating an existing firmware image in the
                                //!< specified slot. NVMe only.
    bool ignoreStatusOfFinalSegment; //!< This is a legacy compatibility option. Some old drives do not
                                     //!< return status on the last segment, but the download is
                                     //!< successful and this ignores the failing status from the OS and
                                     //!< reports SUCCESS when set to true.
    bool forceCommitActionValid; //!< NVMe only. Set to true when \a forceCommitAction is to be used to
                                 //!< override behavior. \since V2
    uint8_t forceCommitAction; //!< NVMe only. forceCommitActionValid must be true to use this. Must match
                               //!< the NVMe specification for the action and must be supported by the
                               //!< device. \since V2
    bool disableResetAfterCommit; //!< NVMe only. Set to true to prevent this software from performing a
                                  //!< reset after the commit. \since V2
    uint32_t segmentSizeBytes; //!< Segment/transfer size in bytes. 0 = auto-select from the supported
                               //!< modes. Authoritative for V4 consumers of the new library, and for
                               //!< 0 the legacy \a segmentSize field is used as a fallback; use
                               //!< set_firmwareUpdateSegmentSize() so \a segmentSize (512B blocks)
                               //!< stays in sync for older libraries that only read \a segmentSize.
                               //!< \since V4
} firmwareUpdateDataV4;

M_PARAM_RO(2)
static eReturnValues check_For_Power_Cycle_Required(eReturnValues ret, const tDevice* device)
{
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
    // Check if the device needs a power cycle to complete the update...This has been necessary in Windows with the
    // Intel NVMe driver in some cases
    if (ret == SUCCESS && get_Device_DriveType(device) == NVME_DRIVE)
    {
        // we do not already have a "Power cycle is requied" return code, so need to check the firmware log for the NVMe
        // device to see if the "next active" slot value is non-zero. If it is non-zero then the low-level driver did
        // not issue the necessary reset for activation. read the firmware log for more information
        DECLARE_ZERO_INIT_ARRAY(uint8_t, firmwareLog, 512);
        nvmeGetLogPageCmdOpts firmwareLogOpts;
        M_INITIALIZE_STRUCTURE(&firmwareLogOpts, sizeof(nvmeGetLogPageCmdOpts));
        firmwareLogOpts.addr    = firmwareLog;
        firmwareLogOpts.dataLen = 512;
        firmwareLogOpts.lid     = 3;
        firmwareLogOpts.nsid    = 0;
        if (SUCCESS == nvme_Get_Log_Page(device, &firmwareLogOpts))
        {
            if (is_Empty(firmwareLog, 512))
            {
                // if the driver is saying this command passed, but the data is empty, it is a driver bug but this is a
                // driver with a known need for the power cycle to happen. For some reason, this driver will do the
                // update, but attempting to read this log gives back zeros until you close all software (closing all
                // handles is not enough) and return empty data for this log.
                ret = POWER_CYCLE_REQUIRED;
            }
            else
            {
                // uint8_t activeSlot = get_bit_range_uint8(firmwareLog[0], 2, 0);
                uint8_t nextSlotToBeActivated = get_bit_range_uint8(firmwareLog[0], 6, 4);
                if (nextSlotToBeActivated != 0)
                {
                    ret = POWER_CYCLE_REQUIRED;
                }
                // this is a workaround where this log is reported empty, which is NOT correct, but seems to match when
                // the power cycle is actually needed to complete activation -TJE This is most likely an Intel Driver
                // caching problem from what I can tell when debugging this issue.
                if (is_Empty(firmwareLog, 512))
                {
                    ret = POWER_CYCLE_REQUIRED;
                }
            }
        }
    }
    return ret;
#else
    // this is a windows only issue, so just return
    M_USE_UNUSED(device);
    return ret;
#endif //_WIN32 and WINVER >= WIN10
}

// Both the version and size must support the byte-valued field.
static M_INLINE bool fwdl_opts_is_V4(const firmwareUpdateData* M_NONNULL options)
{
    return options->version >= FIRMWARE_UPDATE_DATA_VERSION_V4 && options->size >= sizeof(firmwareUpdateDataV4);
}

M_PARAM_RW(1)
OPENSEA_OPERATIONS_API void set_firmwareUpdateSegmentSize(firmwareUpdateData* M_NONNULL options,
                                                          uint32_t             segmentSizeBytes)
{
    if (options == M_NULLPTR || !fwdl_opts_is_V4(options))
    {
        // only V4 structures have the byte-valued field
        return;
    }
    options->segmentSizeBytes = segmentSizeBytes;
    // Keep the legacy field (512B blocks) in sync so older libraries that only read segmentSize still honor
    // the requested size when handed a V4 structure. Non-512B-multiple byte values floor there.
    options->segmentSize = (segmentSizeBytes == FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO)
                              ? UINT16_C(0)
                              : M_STATIC_CAST(uint16_t,
                                              M_Min(segmentSizeBytes / C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE),
                                                    UINT32_C(0xFFFF)));
}

M_PARAM_RO(1)
static void deferred_download_compat_warning(const tDevice* M_NONNULL device)
{
    if (get_Hack_SCSI_WriteBuffer_No_Deferred_Download(device))
    {
        if (device->deviceVerbosity > VERBOSITY_QUIET)
        {
            print_str(
                "\nWARNING: This controller is known to filter the SCSI write-buffer command and block "
                "deferred download.\n");
            print_str("         If the firmware update fails, try using segmented download instead.\n\n");
        }
    }
}

static eReturnValues get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(
    const tDevice* M_NONNULL device, ptrFwdlSupportedModes M_NONNULL supportedModes,
    uint32_t* M_NULLABLE writeBuffer10Modes, uint32_t* M_NULLABLE writeBuffer16Modes);

typedef struct s_fwdlSCSICommandModes
{
    uint32_t writeBuffer10Modes;
    uint32_t writeBuffer16Modes;
    bool reportAllValid;
} fwdlSCSICommandModes;

static eReturnValues fwdl_Discover_Supported_FWDL_Modes(const tDevice* M_NONNULL device,
                                                        ptrFwdlSupportedModes M_NONNULL supportedModes,
                                                        fwdlSCSICommandModes* M_NULLABLE scsiModes);

static uint32_t get_fwdl_segment_size_from_os_limits(const tDevice* M_NONNULL device,
                                                     const uint32_t currentUpdateLen,
                                                     const fwdlSupportedModes fwdlSupport,
                                                     const uint32_t microcodelength);

static eSCSICmdSupport fwdl_SCSI_Write_Buffer_Mode_Support(const tDevice* M_NONNULL device,
                                                            uint8_t opcode, eWriteBufferMode mode,
                                                            const fwdlSCSICommandModes* M_NULLABLE scsiModes)
{
    const uint32_t modeBit = UINT32_C(1) << mode;
    if (scsiModes != M_NULLPTR &&
        ((opcode == WRITE_BUFFER_16_CMD ? scsiModes->writeBuffer16Modes : scsiModes->writeBuffer10Modes) & modeBit))
    {
        return SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
    }
    if (device->drive_info.passThroughHacks.scsiHacks.noReportSupportedOperations ||
        device->drive_info.scsiVersion < SCSI_VERSION_SPC_3)
    {
        if (scsiModes != M_NULLPTR && scsiModes->reportAllValid && opcode == WRITE_BUFFER_CMD &&
            !(scsiModes->writeBuffer10Modes & BIT31))
        {
            return SCSI_CMD_SUPPORT_NOT_SUPPORTED;
        }
        return SCSI_CMD_SUPPORT_UNKNOWN;
    }
    scsiOperationCodeInfoRequest request;
    M_INITIALIZE_STRUCTURE(&request, sizeof(request));
    request.operationCode = opcode;
    request.serviceActionValid = true;
    request.serviceAction = C_CAST(uint16_t, mode);
    eSCSICmdSupport support = is_SCSI_Operation_Code_Supported(device, &request);
    if (!request.requestRetriedWithoutSA &&
        (support == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD ||
         support == SCSI_CMD_SUPPORT_SUPPORTED_VENDOR_SPECIFIC))
    {
        return support;
    }

    fwdlSupportedModes reported;
    M_INITIALIZE_STRUCTURE(&reported, sizeof(reported));
    uint32_t modes10 = 0;
    uint32_t modes16 = 0;
    eReturnValues reportRet;
    if (scsiModes != M_NULLPTR && scsiModes->reportAllValid)
    {
        modes10 = scsiModes->writeBuffer10Modes;
        modes16 = scsiModes->writeBuffer16Modes;
        reportRet = SUCCESS;
    }
    else
    {
        reportRet = get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(device, &reported, &modes10, &modes16);
    }
    if (reportRet == MEMORY_FAILURE)
    {
        print_tDevice_Verbose_String(device, VERBOSITY_QUIET,
                                     "Error: unable to allocate SCSI operation-code report.\n");
    }
    if (reportRet == SUCCESS && (C_CAST(uint32_t, mode) < 32) &&
        ((opcode == WRITE_BUFFER_16_CMD ? modes16 : modes10) & (UINT32_C(1) << mode)))
    {
        return SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD;
    }
    if (reportRet == SUCCESS && opcode == WRITE_BUFFER_CMD && !(modes10 & BIT31))
    {
        return SCSI_CMD_SUPPORT_NOT_SUPPORTED;
    }
    if (request.requestRetriedWithoutSA || support != SCSI_CMD_SUPPORT_NOT_SUPPORTED)
    {
        support = SCSI_CMD_SUPPORT_UNKNOWN;
    }
    return support;
}

static bool fwdl_SCSI_Write_Buffer_16_Mode_Supported(const tDevice* M_NONNULL device, eWriteBufferMode mode,
                                                      const fwdlSCSICommandModes* M_NULLABLE scsiModes)
{
    const eSCSICmdSupport support = fwdl_SCSI_Write_Buffer_Mode_Support(device, WRITE_BUFFER_16_CMD, mode, scsiModes);
    return support == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD ||
           support == SCSI_CMD_SUPPORT_SUPPORTED_VENDOR_SPECIFIC;
}

static eReturnValues fwdl_SCSI_Select_Write_Buffer(const tDevice* M_NONNULL device, eWriteBufferMode mode,
                                                    bool requires16, bool* M_NONNULL use16,
                                                    const fwdlSCSICommandModes* M_NULLABLE scsiModes)
{
    *use16 = requires16 ||
             fwdl_SCSI_Write_Buffer_Mode_Support(device, WRITE_BUFFER_CMD, mode, scsiModes) ==
                 SCSI_CMD_SUPPORT_NOT_SUPPORTED;
    if (*use16 && !fwdl_SCSI_Write_Buffer_16_Mode_Supported(device, mode, scsiModes))
    {
        print_tDevice_Verbose_String(device, VERBOSITY_QUIET,
                                     "Error: WRITE BUFFER(16) support for this mode was not reported.\n");
        return TRANSFER_SIZE_UNAVAILABLE;
    }
    return SUCCESS;
}

static bool fwdl_SCSI_Can_Use_Windows_Firmware_API(const tDevice* M_NONNULL device, eDownloadMode mode,
                                                    uint32_t imageLength, uint32_t segmentSize)
{
#if defined(_WIN32) && defined(WINVER) && WINVER >= SEA_WIN32_WINNT_WIN10
    const uint32_t alignment = device->os_info.fwdlIOsupport.payloadAlignment;
    if (device->os_info.fwdlIOsupport.fwdlIOSupported && mode == DL_FW_DEFERRED && alignment != 0 &&
        segmentSize != 0 && imageLength % alignment == 0 && segmentSize % alignment == 0)
    {
        const uint32_t remainder = imageLength % segmentSize;
        const uint32_t maxTransfer = device->os_info.fwdlIOsupport.maxXferSize;
        return segmentSize <= maxTransfer &&
               (remainder == 0 || remainder < maxTransfer);
    }
#else
    M_USE_UNUSED(device);
    M_USE_UNUSED(mode);
    M_USE_UNUSED(imageLength);
    M_USE_UNUSED(segmentSize);
#endif
    return false;
}

static eReturnValues fwdl_Choose_Download_Mode(const tDevice* M_NONNULL device,
                                                firmwareUpdateData* M_NONNULL options,
                                                const fwdlSupportedModes* M_NONNULL support,
                                                bool* M_NONNULL automaticModeDetection)
{
    const bool offsetZeroOnly = get_Device_DriveType(device) == SCSI_DRIVE &&
                                support->driveOffsetBoundaryInBytes == 0;
    *automaticModeDetection = options->dlMode == FWDL_UPDATE_MODE_AUTOMATIC;
    if (*automaticModeDetection)
    {
        options->dlMode = support->recommendedDownloadMode;
        if (get_Hack_SCSI_WriteBuffer_No_Deferred_Download(device) && !offsetZeroOnly)
        {
            options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
        }
        if (offsetZeroOnly && !support->fullBuffer)
        {
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Error: only offset zero is supported, and full-buffer download was not reported.\n");
            }
            return NOT_SUPPORTED;
        }
    }
    else if (offsetZeroOnly &&
             (options->dlMode == FWDL_UPDATE_MODE_SEGMENTED ||
              options->dlMode == FWDL_UPDATE_MODE_DEFERRED ||
              options->dlMode == FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE ||
              options->dlMode == FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE))
    {
        if (device->deviceVerbosity > VERBOSITY_QUIET)
        {
            print_str("Error: offset download modes are disabled because the device supports only offset zero.\n");
        }
        return NOT_SUPPORTED;
    }
    return SUCCESS;
}

static eWriteBufferMode fwdl_SCSI_Download_Mode(eDownloadMode mode)
{
    switch (mode)
    {
    case DL_FW_DEFERRED: return SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER;
    case DL_FW_DEFERRED_SELECT_ACTIVATE: return SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER;
    default: return SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE;
    }
}

static eReturnValues fwdl_Download_Data_Segment(const tDevice* M_NONNULL device,
                                                eDownloadMode mode,
                                                uint32_t offset,
                                                uint32_t length,
                                                uint8_t* M_NONNULL data,
                                                uint8_t slot,
                                                bool selectActivationEvents,
                                                uint8_t activationEvents,
                                                bool useWriteBuffer16,
                                                bool firstSegment,
                                                bool lastSegment,
                                                uint32_t timeout,
                                                bool nvmeForceCA,
                                                uint8_t nvmeCommitAction,
                                                bool nvmeDisableReset)
{
    if (useWriteBuffer16)
    {
        return scsi_Write_Buffer_16(device, fwdl_SCSI_Download_Mode(mode),
                                    selectActivationEvents && mode == DL_FW_DEFERRED_SELECT_ACTIVATE
                                        ? activationEvents : UINT8_C(0),
                                    slot, offset, length, data, firstSegment, lastSegment, timeout);
    }
    if (selectActivationEvents && mode == DL_FW_DEFERRED_SELECT_ACTIVATE)
    {
        return scsi_Write_Buffer(device, SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER,
                                 activationEvents, slot, offset, length, data, firstSegment, lastSegment, timeout);
    }
    return firmware_Download_Command(device, mode, offset, length, data, slot, false, firstSegment, lastSegment,
                                     timeout, nvmeForceCA, nvmeCommitAction, nvmeDisableReset);
}

static bool fwdl_Retry_As_Segmented(const tDevice* M_NONNULL device,
                                    firmwareUpdateData* M_NONNULL options,
                                    eDownloadMode* M_NONNULL mode,
                                    bool automaticModeDetection,
                                    bool segmentedModeAvailable,
                                    uint32_t offset)
{
    if (!automaticModeDetection || !segmentedModeAvailable || offset != 0 ||
        (*mode != DL_FW_DEFERRED && *mode != DL_FW_DEFERRED_SELECT_ACTIVATE))
    {
        return false;
    }

    const eDriveType driveType = get_Device_DriveType(device);
    // ATA aborts are ambiguous; SCSI retries only invalid CDB fields, not invalid image data.
    const bool retry = (driveType == ATA_DRIVE &&
                        (device->drive_info.lastCommandRTFRs.status & ATA_STATUS_BIT_ERROR) &&
                        (device->drive_info.lastCommandRTFRs.error & ATA_ERROR_BIT_ABORT)) ||
                       (driveType == SCSI_DRIVE &&
                        is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN));
    if (!retry)
    {
        return false;
    }

    options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
    *mode = DL_FW_SEGMENTED;
    if (device->deviceVerbosity > VERBOSITY_QUIET)
    {
        print_str("\nAutomatic deferred download failed. Either the drive does not support this mode\n");
        print_str("or this is an invalid firmware image for this device.\n");
        print_str("Retrying the download with segmented download mode to verify.\n");
        flush_stdout();
    }
    return true;
}

//! \brief The ATA maximum transfer size for firmware updates
#define ATA_DOWNLOAD_LIMIT_IN_BYTES  UINT32_C(33553920)

//! \brief The SCSI maximum transfer size for firmware updates using Write buffer 10
#define SCSI_DOWNLOAD_LIMIT_IN_BYTES UINT32_C(0xFFFFFF)

// Normal segmented updates use small transfers, so use the ATA limit as the practical image limit
// for both protocols unless a SCSI device reports a different maximum.
#define SCSI_DEFAULT_IMAGE_LIMIT_IN_BYTES ATA_DOWNLOAD_LIMIT_IN_BYTES

#if defined(_WIN32) && defined(WINVER) && WINVER >= SEA_WIN32_WINNT_WIN10
static uint32_t fwdl_Clamp_To_Windows_Firmware_API(const tDevice* M_NONNULL device, eDownloadMode mode,
                                                    uint32_t segmentSize, uint32_t imageLength,
                                                    const fwdlSupportedModes support)
{
    const eDriveType driveType = get_Device_DriveType(device);
    if (segmentSize == 0 || !device->os_info.fwdlIOsupport.fwdlIOSupported ||
        (driveType != NVME_DRIVE && mode != DL_FW_DEFERRED) ||
        segmentSize <= device->os_info.fwdlIOsupport.maxXferSize)
    {
        return segmentSize;
    }

    const uint32_t apiSize = get_fwdl_segment_size_from_os_limits(device, segmentSize, support, imageLength);
    if (driveType == SCSI_DRIVE &&
        (apiSize == 0 || ((imageLength - UINT32_C(1)) / apiSize) * apiSize > SCSI_DOWNLOAD_LIMIT_IN_BYTES ||
         M_Min(apiSize, imageLength) > SCSI_DOWNLOAD_LIMIT_IN_BYTES ||
         !fwdl_SCSI_Can_Use_Windows_Firmware_API(device, mode, imageLength, apiSize)))
    {
        return segmentSize;
    }
    return apiSize;
}
#endif

M_PARAM_RO(1)
M_PARAM_RW(3)
static eReturnValues get_SCSI_FWDL_Microcode_Status(const tDevice* M_NONNULL device,
                                                    uint8_t bufferID,
                                                    ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    supportedModes->microcodeStatusValid = false;
    if (!supportedModes->additionalMicrocodeStatus)
    {
        return NOT_SUPPORTED;
    }
    const uint32_t statusLength = UINT32_C(16);
    uint8_t* status = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(statusLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (status == M_NULLPTR)
    {
        return MEMORY_FAILURE;
    }

    const eReturnValues result =
        scsi_Read_Buffer(device, SCSI_RB_READ_MICROCODE_STATUS, bufferID, 0, statusLength, status);
    if (result == SUCCESS)
    {
        supportedModes->microcodeStatusBufferID = bufferID;
        supportedModes->activatedMicrocodeStatus = C_CAST(SCSIActivatedMicrocodeStatus, status[0]);
        supportedModes->redundantMicrocodeStatus = C_CAST(SCSIRedundantMicrocodeStatus, status[1]);
        supportedModes->downloadMicrocodeStatus = C_CAST(SCSIDownloadMicrocodeStatus, status[2]);
        supportedModes->downloadMicrocodeMaximumSize =
            M_BytesTo4ByteValue(status[4], status[5], status[6], status[7]);
        supportedModes->downloadMicrocodeExpectedBufferOffset =
            M_BytesTo4ByteValue(status[12], status[13], status[14], status[15]);
        supportedModes->microcodeStatusValid = true;
    }
    safe_free_aligned(&status);
    return result;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
OPENSEA_OPERATIONS_API eReturnValues firmware_Download(const tDevice* M_NONNULL      device,
                                                       firmwareUpdateData* M_NONNULL options)
{
    eReturnValues ret = SUCCESS;
#ifdef _DEBUG
    printf("--> %s\n", __FUNCTION__);
#endif

    // first verify the provided structure info to make sure it is compatible.

    if (options != M_NULLPTR && options->version >= FIRMWARE_UPDATE_DATA_VERSION_V1 &&
        options->size >= sizeof(firmwareUpdateDataV1))
    {
        bool    nvmeForceCA           = false;
        bool    nvmeforceDisableReset = false;
        uint8_t nvmeForceCommitAction = UINT8_C(0); // since bool is zero, this will not matter
        if (options->version >= FIRMWARE_UPDATE_DATA_VERSION_V2 && options->size >= sizeof(firmwareUpdateDataV2))
        {
            nvmeForceCA           = options->forceCommitActionValid;
            nvmeForceCommitAction = options->forceCommitAction;
            nvmeforceDisableReset = options->disableResetAfterCommit;
        }
        if (fwdl_opts_is_V4(options) && (options->segmentSizeBytes != 0 || options->segmentSize != 0))
        {
            // V4 precedence: segmentSizeBytes is authoritative when set; otherwise fall back to the legacy
            // segmentSize field (512B blocks), since callers that predate the byte-valued field (e.g. command
            // line segment size overrides) set it directly. Both 0 = auto-select. The byte-valued field is kept
            // byte-accurate; the legacy field is only a compatibility mirror.
            const uint32_t effectiveBytes = (options->segmentSizeBytes != 0)
                                               ? options->segmentSizeBytes
                                               : (C_CAST(uint32_t, options->segmentSize)
                                                  * C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE));
            options->segmentSizeBytes = effectiveBytes;
            // mirror the legacy field only when exactly representable in 512B blocks - floor-clamping
            // would silently turn out-of-range overrides into a different (or auto) selection
            options->segmentSize = (effectiveBytes % C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE) == 0 &&
                                    effectiveBytes <= UINT32_C(0xFFFF) * C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE))
                                      ? M_STATIC_CAST(
                                            uint16_t, effectiveBytes / C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE))
                                      : UINT16_C(0);
        }
        if (options->version < FIRMWARE_UPDATE_DATA_VERSION_V3)
        {
            // older structures reused the eDownloadMode enum in cmds.h
            // While v3 should be backwards compatible, do a translation here before entering the remaining code
            switch (C_CAST(eDownloadMode, options->dlMode))
            {
            case DL_FW_ACTIVATE:
                options->dlMode = FWDL_UPDATE_MODE_ACTIVATE;
                break;
            case DL_FW_FULL:
                options->dlMode = FWDL_UPDATE_MODE_FULL;
                break;
            case DL_FW_TEMP:
                options->dlMode = FWDL_UPDATE_MODE_TEMP;
                break;
            case DL_FW_SEGMENTED:
                options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
                break;
            case DL_FW_DEFERRED:
                options->dlMode = FWDL_UPDATE_MODE_DEFERRED;
                break;
            case DL_FW_DEFERRED_SELECT_ACTIVATE:
                options->dlMode = FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE;
                break;
#if defined(_WIN32) && defined(REAL_MSVC) && !IS_MSVC_VERSION(MSVC_2022_17_0)
                // visual studio complains about this NOT being here and GCC does the opposite...so only add this case
                // for visual studio.
            case FWDL_UPDATE_MODE_AUTOMATIC:
#endif                          //_MSC_VER
            case DL_FW_UNKNOWN: // no direct translation, but call it automatic mode
                options->dlMode = FWDL_UPDATE_MODE_AUTOMATIC;
                break;
            }
        }

        bool               automaticModeDetection = false;
        fwdlSupportedModes fwdlSupport;
        M_INITIALIZE_STRUCTURE(&fwdlSupport, sizeof(fwdlSupportedModes));
        fwdlSupport.version = FWDL_MODES_SUPPORTED_VERSION;
        fwdlSupport.size    = sizeof(fwdlSupportedModes);
        fwdlSCSICommandModes scsiModes;
        M_INITIALIZE_STRUCTURE(&scsiModes, sizeof(scsiModes));
        ret = fwdl_Discover_Supported_FWDL_Modes(device, &fwdlSupport, &scsiModes);
        if (ret == MEMORY_FAILURE || (ret != SUCCESS && options->dlMode == FWDL_UPDATE_MODE_AUTOMATIC))
        {
            return ret;
        }
        ret = fwdl_Choose_Download_Mode(device, options, &fwdlSupport, &automaticModeDetection);
        if (ret != SUCCESS)
        {
            return ret;
        }

        // send test unit ready to determine if spinup command is required. If it is, send the SCSI start-stop unit
        // command to do the spinup.
        scsiStatus turStatus;
        M_INITIALIZE_STRUCTURE(&turStatus, sizeof(scsiStatus));
        scsi_Test_Unit_Ready(device, &turStatus); // Note: Not checking for success because we want to evaluate the
                                                  // received sense data ourselves in this case-TJE
        if (turStatus.senseKey == SENSE_KEY_NOT_READY)
        {
            // check for "initializing command required"
            if (turStatus.asc == 0x04 && turStatus.ascq == 0x02)
            {
                // send the start-stop unit command with the "start" bit set to one.
                // We should only hit this on anything scsi encapsulated either by a SATL or RAID controller or a native
                // SCSI drive that needs a spin up before receiving any other commands.
                scsi_Start_Stop_Unit(device, false, 0, 0, false, false, true);
            }
        }

        // Adding a flush cache here because it is occasionally needed on some devices. It is just a precaution to avoid
        // potential issues with firmware not flushing when it activates new code.
        flush_Cache(device);

        if (options->dlMode == FWDL_UPDATE_MODE_ACTIVATE)
        {
            if (get_Device_DriveType(device) == NVME_DRIVE && options->existingFirmwareImage &&
                options->firmwareSlot == 0)
            {
                // cannot activate slot 0 for an existing image. Value should be between 1 and 7
                // Activating with slot 0 is only allowed for letting the controller choose an image for replacing after
                // sending it to the drive. Not applicable for switching slots
                return NOT_SUPPORTED;
            }
            bool useWriteBuffer16Activation = false;
            if (get_Device_DriveType(device) == SCSI_DRIVE)
            {
                bool useWindowsAPI = false;
#if defined(_WIN32) && defined(WINVER) && WINVER >= SEA_WIN32_WINNT_WIN10
                useWindowsAPI = device->os_info.fwdlIOsupport.fwdlIOSupported;
#endif
                if (!useWindowsAPI)
                {
                    ret = fwdl_SCSI_Select_Write_Buffer(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE,
                                                         false, &useWriteBuffer16Activation, &scsiModes);
                }
                if (ret != SUCCESS)
                {
                    return ret;
                }
            }
            os_Lock_Device(device);
            if (useWriteBuffer16Activation)
            {
                ret = scsi_Write_Buffer_16(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE, 0,
                                          options->firmwareSlot, 0, 0, M_NULLPTR, false, false, 60);
            }
            else
            {
                ret = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                options->firmwareSlot, options->existingFirmwareImage, false, false, 60,
                                                nvmeForceCA, nvmeForceCommitAction, nvmeforceDisableReset);
            }
            options->activateFWTime = options->avgSegmentDlTime = get_tDevice_Last_Command_Completion_Time_NS(device);
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
            if (!useWriteBuffer16Activation && get_Device_DriveType(device) != NVME_DRIVE &&
                ret == OS_PASSTHROUGH_FAILURE &&
                device->os_info.fwdlIOsupport.fwdlIOSupported &&
                get_Device_OS_Info_Last_Error(device) == ERROR_INVALID_FUNCTION)
            {
                // This means that we encountered a driver that is not allowing us to issue the Win10 API Firmware
                // activate call for some unknown reason. This doesn't happen with Microsoft's AHCI driver though...
                // Instead, we should disable the use of the API and retry with passthrough to perform the activation.
                // This is not preferred at all. We want to use the Win10 API whenever possible so the system is ready
                // for the changes to the bus and drive information so that it is less likely to BSOD like we used to
                // see in older versions of Windows.
                M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = false;
                if (get_Device_DriveType(device) == SCSI_DRIVE)
                {
                    ret = fwdl_SCSI_Select_Write_Buffer(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE,
                                                         false, &useWriteBuffer16Activation, &scsiModes);
                }
                else
                {
                    ret = SUCCESS;
                }
                if (ret == SUCCESS && useWriteBuffer16Activation)
                {
                    ret = scsi_Write_Buffer_16(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE, 0,
                                              options->firmwareSlot, 0, 0, M_NULLPTR, false, false, 60);
                }
                else if (ret == SUCCESS)
                {
                    ret = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                    options->firmwareSlot, options->existingFirmwareImage, false, false,
                                                    60, nvmeForceCA, nvmeForceCommitAction, nvmeforceDisableReset);
                }
                options->activateFWTime = options->avgSegmentDlTime =
                    get_tDevice_Last_Command_Completion_Time_NS(device);
                M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = true;
            }
#endif //_WIN32 and WINVER >= WIN10
            os_Unlock_Device(device);
            ret = check_For_Power_Cycle_Required(ret, device);
            return ret;
        }
        if (options->firmwareMemoryLength == 0)
        {
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Error: empty file\n");
            }
            return FAILURE;
        }
        if (get_Device_DriveType(device) == ATA_DRIVE &&
            options->firmwareMemoryLength % LEGACY_DRIVE_SEC_SIZE != 0)
        {
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Error: ATA firmware image length must be a multiple of 512 bytes.\n");
            }
            return BAD_PARAMETER;
        }
        if (get_Device_DriveType(device) == ATA_DRIVE &&
            options->firmwareMemoryLength > ATA_DOWNLOAD_LIMIT_IN_BYTES)
        {
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Error: firmware image exceeds the command's supported size.\n");
            }
            return TRANSFER_SIZE_UNAVAILABLE;
        }
        if (get_Device_DriveType(device) == SCSI_DRIVE)
        {
            if (fwdlSupport.additionalMicrocodeStatus && options->bufferID != 0)
            {
                const eReturnValues statusRet =
                    get_SCSI_FWDL_Microcode_Status(device, options->bufferID, &fwdlSupport);
                if (statusRet == MEMORY_FAILURE)
                {
                    return statusRet;
                }
                if (statusRet != SUCCESS && device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    printf("Warning: SCSI microcode status unavailable (status %d).\n", C_CAST(int, statusRet));
                }
            }
            const uint32_t imageLimit =
                fwdlSupport.microcodeStatusValid && fwdlSupport.downloadMicrocodeMaximumSize != 0
                    ? fwdlSupport.downloadMicrocodeMaximumSize
                    : SCSI_DEFAULT_IMAGE_LIMIT_IN_BYTES;
            if ((!fwdlSupport.microcodeStatusValid || fwdlSupport.downloadMicrocodeMaximumSize == 0) &&
                device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("Warning: SCSI firmware maximum size unavailable; using the conservative image limit.\n");
            }
            if (options->firmwareMemoryLength > imageLimit)
            {
                if (device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str("Error: firmware image exceeds the SCSI image size limit.\n");
                }
                return TRANSFER_SIZE_UNAVAILABLE;
            }
        }
        if (options->dlMode == FWDL_UPDATE_MODE_FULL || options->dlMode == FWDL_UPDATE_MODE_TEMP)
        {
            // Full transfers bypass the automatic TPSIU segment cap; a SATL may reject large transfers.
            eDownloadMode mode = DL_FW_FULL;
            if (options->dlMode == FWDL_UPDATE_MODE_TEMP)
            {
                mode = DL_FW_TEMP;
            }
            bool useWriteBuffer16 = false;
            const eWriteBufferMode scsiMode = mode == DL_FW_TEMP ? SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE
                                                                 : SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE;
            if (get_Device_DriveType(device) == SCSI_DRIVE)
            {
                ret = fwdl_SCSI_Select_Write_Buffer(device, scsiMode,
                                                     options->firmwareMemoryLength > SCSI_DOWNLOAD_LIMIT_IN_BYTES,
                                                     &useWriteBuffer16, &scsiModes);
                if (ret != SUCCESS)
                {
                    return ret;
                }
            }
            os_Lock_Device(device);
            // single command to do the whole download
            if (useWriteBuffer16)
            {
                ret = scsi_Write_Buffer_16(device, scsiMode, 0, options->bufferID, 0,
                                          options->firmwareMemoryLength, options->firmwareFileMem, true, true, 60);
            }
            else
            {
                ret = firmware_Download_Command(device, mode, 0, options->firmwareMemoryLength, options->firmwareFileMem,
                                                options->bufferID, false, true, true, 60, nvmeForceCA,
                                                nvmeForceCommitAction, nvmeforceDisableReset);
            }
            options->activateFWTime = options->avgSegmentDlTime = get_tDevice_Last_Command_Completion_Time_NS(device);
            os_Unlock_Device(device);
        }
        else
        {
            eDownloadMode downloadMode         = DL_FW_SEGMENTED;
            uint32_t      downloadSize         = UINT32_C(0);
            uint32_t      downloadBlocks       = UINT32_C(0);
            uint32_t      downloadRemainder    = UINT32_C(0);
            uint32_t      downloadOffset       = UINT32_C(0);
            uint32_t      currentDownloadBlock = UINT32_C(0);
            bool          useWriteBuffer16     = false;
            bool          useWriteBuffer16Activation = false;
            bool          segmentedModeAvailable = true;

            if (get_Device_DriveType(device) == NVME_DRIVE && options->dlMode == FWDL_UPDATE_MODE_SEGMENTED)
            {
                options->dlMode = FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE;
            }
            if (get_Device_DriveType(device) == NVME_DRIVE &&
                options->firmwareMemoryLength % UINT32_C(4) != 0)
            {
                if (device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str("Error: NVMe firmware image length must be a multiple of 4 bytes.\n");
                }
                return BAD_PARAMETER;
            }

            switch (options->dlMode)
            {
            case FWDL_UPDATE_MODE_ACTIVATE:
            case FWDL_UPDATE_MODE_FULL:
            case FWDL_UPDATE_MODE_TEMP:
            case FWDL_UPDATE_MODE_AUTOMATIC:
                // these will not happen as they are already handled above
                return BAD_PARAMETER;
                break;
            case FWDL_UPDATE_MODE_SEGMENTED:
                downloadMode = DL_FW_SEGMENTED;
                break;
            case FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE:
                // use deferred by default, however some SAS drives require the select activate, so let this
                // select the other mode since either one will support the activate command to do code activation.
                downloadMode = DL_FW_DEFERRED;
                if (!fwdlSupport.deferred && fwdlSupport.deferredSelectActivation)
                {
                    downloadMode = DL_FW_DEFERRED_SELECT_ACTIVATE;
                }
                deferred_download_compat_warning(device);
                break;
            case FWDL_UPDATE_MODE_DEFERRED:
                downloadMode = DL_FW_DEFERRED;
                deferred_download_compat_warning(device);
                break;
            case FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE:
                downloadMode = DL_FW_DEFERRED_SELECT_ACTIVATE;
                deferred_download_compat_warning(device);
                break;
            }

            const bool selectActivationEvents = automaticModeDetection &&
                                                get_Device_DriveType(device) == SCSI_DRIVE &&
                                                !fwdlSupport.activateDeferred;
            uint8_t activationEvents = UINT8_C(0);
            if (selectActivationEvents)
            {
                if (fwdlSupport.deferredPowerCycleActivationSupported)
                {
                    activationEvents |= BIT2;
                }
                if (fwdlSupport.deferredHardResetActivationSupported)
                {
                    activationEvents |= BIT1;
                }
                if (fwdlSupport.deferredVendorSpecificActivationSupported)
                {
                    activationEvents |= BIT0;
                }
            }

            // the transfer size stays in bytes end to end. The legacy field is a 16-bit 512B-block
            // value (512B-32MB range), so round-tripping the byte value through it would truncate
            // valid byte-valued overrides (e.g. 256) or floor anything above 32MB
            const uint32_t requestedSize =
                fwdl_opts_is_V4(options) ? options->segmentSizeBytes
                                         : M_STATIC_CAST(uint32_t, options->segmentSize) * LEGACY_DRIVE_SEC_SIZE;
            uint32_t segBytes = get_fwdl_segment_size_for_microcode_V2(
                device, requestedSize, &fwdlSupport, options->firmwareMemoryLength);
#if defined(_WIN32) && defined(WINVER) && WINVER >= SEA_WIN32_WINNT_WIN10
            segBytes = fwdl_Clamp_To_Windows_Firmware_API(device, downloadMode, segBytes,
                                                         options->firmwareMemoryLength, fwdlSupport);
#endif
            if (fwdl_opts_is_V4(options))
            {
                // the byte-valued field reports the actual transfer size used (0 = nothing was selected)
                options->segmentSizeBytes = segBytes;
            }
            // legacy mirror only when exactly representable as 512B blocks
            options->segmentSize =
                (segBytes % C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE) == 0 &&
                 segBytes <= UINT32_C(0xFFFF) * C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE))
                    ? M_STATIC_CAST(uint16_t, segBytes / C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE))
                    : UINT16_C(0);

            if (segBytes == 0)
            {
                // no size met both the device and OS requirements on this hardware, so do not
                // attempt the download at all. The caller can suggest a user override of the
                // segment size if one is possible.
                ret = TRANSFER_SIZE_UNAVAILABLE;
                return ret;
            }
            if (get_Device_DriveType(device) == ATA_DRIVE)
            {
                if (segBytes % LEGACY_DRIVE_SEC_SIZE != 0)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str("Error: ATA firmware segment size must be a multiple of 512 bytes.\n");
                    }
                    return requestedSize != 0 ? BAD_PARAMETER : TRANSFER_SIZE_UNAVAILABLE;
                }
                if (segBytes > ATA_DOWNLOAD_LIMIT_IN_BYTES)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str("Error: ATA firmware maximum transfer size must be less than 32MiB (33,553,920B is the maximum).\n");
                    }
                    return TRANSFER_SIZE_UNAVAILABLE;
                }
            }
            else if (get_Device_DriveType(device) == SCSI_DRIVE)
            {
                // The last starting offset is the largest; the final segment may end beyond it.
                const uint32_t lastOffset =
                    ((options->firmwareMemoryLength - UINT32_C(1)) / segBytes) * segBytes;
                const bool requires16 = lastOffset > SCSI_DOWNLOAD_LIMIT_IN_BYTES ||
                                        M_Min(segBytes, options->firmwareMemoryLength) > SCSI_DOWNLOAD_LIMIT_IN_BYTES;
                const bool useWindowsAPI = !requires16 && fwdl_SCSI_Can_Use_Windows_Firmware_API(
                    device, downloadMode, options->firmwareMemoryLength, segBytes);
                // TODO: A Windows API fallback retries WRITE BUFFER(10) without reselecting WRITE BUFFER(16).
                if (!useWindowsAPI)
                {
                    ret = fwdl_SCSI_Select_Write_Buffer(device, fwdl_SCSI_Download_Mode(downloadMode),
                                                         requires16, &useWriteBuffer16, &scsiModes);
                }
                if (ret != SUCCESS)
                {
                    return ret;
                }
                if (automaticModeDetection && downloadMode != DL_FW_SEGMENTED)
                {
                    const eSCSICmdSupport segmentedSupport = fwdl_SCSI_Write_Buffer_Mode_Support(
                        device, useWriteBuffer16 ? WRITE_BUFFER_16_CMD : WRITE_BUFFER_CMD,
                        SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE, &scsiModes);
                    segmentedModeAvailable = useWriteBuffer16
                        ? (segmentedSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD ||
                           segmentedSupport == SCSI_CMD_SUPPORT_SUPPORTED_VENDOR_SPECIFIC)
                        : segmentedSupport != SCSI_CMD_SUPPORT_NOT_SUPPORTED;
                }
                if (options->dlMode == FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE && !useWindowsAPI)
                {
                    ret = fwdl_SCSI_Select_Write_Buffer(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE,
                                                         false, &useWriteBuffer16Activation, &scsiModes);
                    if (ret != SUCCESS)
                    {
                        return ret;
                    }
                }
            }
            else if (get_Device_DriveType(device) == NVME_DRIVE && segBytes % UINT32_C(4) != 0)
            {
                if (device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str("Error: NVMe firmware segment size must be a multiple of 4 bytes.\n");
                }
                return requestedSize != 0 ? BAD_PARAMETER : TRANSFER_SIZE_UNAVAILABLE;
            }

            downloadSize      = segBytes;
            downloadBlocks    = options->firmwareMemoryLength / downloadSize;
            downloadRemainder = options->firmwareMemoryLength % downloadSize;

#if defined(_WIN32) && defined(WINVER)
#    if WINVER >= SEA_WIN32_WINNT_WIN10
            // saving this for later since we may need to turn it off...
            bool deviceSupportsWinAPI = device->os_info.fwdlIOsupport.fwdlIOSupported;
            if (useWriteBuffer16)
            {
                // WRITE BUFFER(16) is sent through passthrough, so keep activation on the same path.
                M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = false;
            }
            if (get_Device_DriveType(device) != NVME_DRIVE && deviceSupportsWinAPI && downloadMode == DL_FW_DEFERRED)
            {
                // check if alignment requirements will be met
                if (device->os_info.fwdlIOsupport.payloadAlignment == 0 ||
                    options->firmwareMemoryLength % device->os_info.fwdlIOsupport.payloadAlignment ||
                    downloadSize % device->os_info.fwdlIOsupport.payloadAlignment ||
                    downloadRemainder % device->os_info.fwdlIOsupport.payloadAlignment)
                {
                    // turn off use of the windows API since this file cannot meet the alignment requirements for the
                    // whole download
                    M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = false;
                }
                // check if transfer size requirements will be met
                else if (downloadSize > device->os_info.fwdlIOsupport.maxXferSize ||
                         downloadRemainder > device->os_info.fwdlIOsupport.maxXferSize)
                {
                    // transfer size for download or remainder are greater than the API can handle, so just turn it
                    // off... (Unlikely to happen)
                    M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = false;
                }
            }
#    endif // WINVER >= WIN10
#endif     //_WIN32 && WINVER
            ret = SUCCESS;
            os_Lock_Device(device);
            // start the download
            currentDownloadBlock = 0;
            while (currentDownloadBlock < downloadBlocks)
            {
                bool     lastSegment  = false;
                bool     firstSegment = currentDownloadBlock == 0;
                uint32_t fwdlTimeout  = UINT32_C(30);
                if (currentDownloadBlock + 1 == downloadBlocks && downloadRemainder == 0)
                {
                    lastSegment = true;
                    fwdlTimeout = 60;
                }
                ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadSize,
                                                 &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                 selectActivationEvents, activationEvents, useWriteBuffer16,
                                                 firstSegment, lastSegment,
                                                 fwdlTimeout, nvmeForceCA, nvmeForceCommitAction, nvmeforceDisableReset);
                options->avgSegmentDlTime += get_tDevice_Last_Command_Completion_Time_NS(device);

                if (currentDownloadBlock % 20 == 0)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str(".");
                        flush_stdout();
                    }
                }
                if (ret != SUCCESS)
                {
                    if (fwdl_Retry_As_Segmented(device, options, &downloadMode, automaticModeDetection,
                                                segmentedModeAvailable, downloadOffset))
                    {
                        continue;
                    }
                    break;
                }
                currentDownloadBlock++;
                downloadOffset += downloadSize;
            }

            if (downloadRemainder == UINT32_C(0))
            {
                options->activateFWTime = get_tDevice_Last_Command_Completion_Time_NS(device);
            }

            // check to make sure we haven't had a failure yet
            if (!fwdlSupport.seagateDeferredPowerCycleActivate && options->ignoreStatusOfFinalSegment && ret != SUCCESS)
            {
                if (downloadMode == DL_FW_SEGMENTED && downloadRemainder == 0 &&
                    (currentDownloadBlock + 1) == downloadBlocks)
                {
                    // Some SATLs report an unaligned write for the final segment without ATA RTFRs.
                    // When requested, ignore that specific failure for compatibility.
                    if (get_Device_DriveType(device) == ATA_DRIVE && device->drive_info.lastCommandRTFRs.status == 0 &&
                        device->drive_info.lastCommandRTFRs.error == 0)
                    {
                        if (is_Unaligned_Write(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN)) // Check fru?
                        {
                            ret = SUCCESS;
                        }
                    }
                }
            }

            // download remaining data
            if (downloadRemainder > 0 && ret == SUCCESS)
            {
                bool attemptedFinalSegment = false;
#if defined(_WIN32) && defined(WINVER)
#    if WINVER >= SEA_WIN32_WINNT_WIN10
                // If we are here, then this is windows and the Windows 10 API may be being used below.
                // Because of this, there are additional allignment requirements for the segments that we must meet.
                // So now we are going to check if this meets those requirements...if not, we need to allocate a
                // different buffer that meets the requirements, copy the data to it, then send the command. - TJE
                if (get_Device_DriveType(device) != NVME_DRIVE && device->os_info.fwdlIOsupport.fwdlIOSupported &&
                    downloadMode == DL_FW_DEFERRED) // checking to see if Windows says the FWDL API is supported
                {
                    if (downloadRemainder < device->os_info.fwdlIOsupport.maxXferSize &&
                        (downloadRemainder % device->os_info.fwdlIOsupport.payloadAlignment == 0))
                    {
                        // we're fine, just issue the command
                        attemptedFinalSegment = true;
                        ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadRemainder,
                                                         &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                         selectActivationEvents, activationEvents, useWriteBuffer16,
                                                         currentDownloadBlock == 0, true, 60, nvmeForceCA,
                                                         nvmeForceCommitAction, nvmeforceDisableReset);
                    }
                    else if (!(downloadRemainder < device->os_info.fwdlIOsupport.maxXferSize))
                    {
                        // This shouldn't happen. We should catch that the individual chunks or remainder are too big
                        // and shouldn't fall into here...
                        ret = OS_PASSTHROUGH_FAILURE;
                    }
                    else if (downloadRemainder % device->os_info.fwdlIOsupport.payloadAlignment)
                    {
                        // This SHOULDN'T happen. We should catch that this won't work earlier when we check if the file
                        // meets alignment requirements or not.
                        ret = OS_PASSTHROUGH_FAILURE;
                    }
                }
                else // not supported, so nothing else needs to be done other than issue the command
                {
                    attemptedFinalSegment = true;
                    ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadRemainder,
                                                     &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                     selectActivationEvents, activationEvents, useWriteBuffer16,
                                                     currentDownloadBlock == 0, true, 60, nvmeForceCA,
                                                     nvmeForceCommitAction, nvmeforceDisableReset);
                }
#    else
                // not windows 10 API, so just issue the command
                attemptedFinalSegment = true;
                ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadRemainder,
                                                 &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                 selectActivationEvents, activationEvents, useWriteBuffer16,
                                                 currentDownloadBlock == 0, true, 60, nvmeForceCA,
                                                 nvmeForceCommitAction, nvmeforceDisableReset);
#    endif
#else
                // not windows 10 API, so just issue the command
                attemptedFinalSegment = true;
                ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadRemainder,
                                                 &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                 selectActivationEvents, activationEvents, useWriteBuffer16,
                                                 currentDownloadBlock == 0, true, 60, nvmeForceCA,
                                                 nvmeForceCommitAction, nvmeforceDisableReset);
#endif
                if (attemptedFinalSegment && ret != SUCCESS &&
                    fwdl_Retry_As_Segmented(device, options, &downloadMode, automaticModeDetection,
                                            segmentedModeAvailable, downloadOffset))
                {
                    options->avgSegmentDlTime += get_tDevice_Last_Command_Completion_Time_NS(device);
                    ret = fwdl_Download_Data_Segment(device, downloadMode, downloadOffset, downloadRemainder,
                                                     &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                     selectActivationEvents, activationEvents, useWriteBuffer16,
                                                     true, true, 60,
                                                     nvmeForceCA, nvmeForceCommitAction, nvmeforceDisableReset);
                }
                if (device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str(".");
                    flush_stdout();
                }
                if (!fwdlSupport.seagateDeferredPowerCycleActivate && options->ignoreStatusOfFinalSegment &&
                    ret != SUCCESS)
                {
                    if (downloadMode == DL_FW_SEGMENTED)
                    {
                        // Some SATLs report an unaligned write for the final segment without ATA RTFRs.
                        // When requested, ignore that specific failure for compatibility.
                        if (get_Device_DriveType(device) == ATA_DRIVE &&
                            device->drive_info.lastCommandRTFRs.status == 0 &&
                            device->drive_info.lastCommandRTFRs.error == 0)
                        {
                            if (is_Unaligned_Write(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
                            {
                                ret = SUCCESS;
                            }
                        }
                    }
                }
                options->activateFWTime = get_tDevice_Last_Command_Completion_Time_NS(device);
                options->avgSegmentDlTime += get_tDevice_Last_Command_Completion_Time_NS(device);
            }
            if (options->dlMode == FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE && ret == SUCCESS)
            {
                delay_Milliseconds(100); // This is here because there seems to be a need for a delay. If activating too
                                         // quickly after the Firmware is downloaded, it seems to fail. This works - TJE
                // send an activate command (not an existing slot, this is a new image activation)
                if (useWriteBuffer16Activation)
                {
                    ret = scsi_Write_Buffer_16(device, SCSI_WB_ACTIVATE_DEFERRED_MICROCODE, 0,
                                              options->firmwareSlot, 0, 0, M_NULLPTR, false, false, 60);
                }
                else
                {
                    ret = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                    options->firmwareSlot, false, false, false, 60, nvmeForceCA,
                                                    nvmeForceCommitAction, nvmeforceDisableReset);
                }
                options->activateFWTime = options->avgSegmentDlTime =
                    get_tDevice_Last_Command_Completion_Time_NS(device);
                ret = check_For_Power_Cycle_Required(ret, device);
            }
            else if (ret == SUCCESS && automaticModeDetection && !fwdlSupport.activateDeferred &&
                     (downloadMode == DL_FW_DEFERRED || downloadMode == DL_FW_DEFERRED_SELECT_ACTIVATE))
            {
                if (selectActivationEvents && downloadMode == DL_FW_DEFERRED_SELECT_ACTIVATE &&
                    !fwdlSupport.deferredPowerCycleActivationSupported && device->deviceVerbosity > VERBOSITY_QUIET)
                {
                    print_str("Power-cycle activation was not reported; activation after a power cycle is not guaranteed.\n");
                }
                // TODO: Consider a more precise status when the activation method is unknown.
                ret = POWER_CYCLE_REQUIRED;
            }
            os_Unlock_Device(device);
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                print_str("\n");
            }
            options->avgSegmentDlTime /= C_CAST(uint64_t, currentDownloadBlock) + UINT64_C(1);
#if defined(_WIN32) && defined(WINVER)
#    if WINVER >= SEA_WIN32_WINNT_WIN10
            // restore this value back to what it was (if it was ever even changed)
            M_CONST_CAST(tDevice*, device)->os_info.fwdlIOsupport.fwdlIOSupported = deviceSupportsWinAPI;

            if (downloadMode == DL_FW_SEGMENTED && fwdlSupport.seagateDeferredPowerCycleActivate && ret == SUCCESS)
            {
                ret = POWER_CYCLE_REQUIRED;
            }
#    endif // WINVER >= WIN10
#endif     //_WIN32 && WINVER
        }
    }
    else // invalid or incompatible update structure.
    {
        ret = BAD_PARAMETER;
    }

#ifdef _DEBUG
    printf("<-- %s (%d)\n", __FUNCTION__, ret);
#endif
    return ret;
}

#define SUPPORTED_FWDL_MODES_VERSION_V1 1

//! \brief Structure representing the supported download modes by a device, as of version 1.
//! \details This internal copy exists only so the size and version of a caller-supplied
//! structure can be validated on any CPU. Fields added in later versions are marked with
//! \since tags on the copies for those versions.
//! \note Do not use directly. The current public structure (\a fwdlSupportedModes) is
//! defined in firmware_download.h.
typedef struct s_supportedDLModesV1
{
    size_t   size; //!< set to sizeof(s_supportedDLModesV1)
    uint32_t version; //!< set to SUPPORTED_FWDL_MODES_VERSION_V1
    bool downloadMicrocodeSupported; //!< Set to true to indicate this device supports updating
                                     //!< firmware. Only likely false on really old SCSI or
                                     //!< ATA drives.
    bool fullBuffer; //!< The full image download in a single command is supported. Equivalent
                     //!< to FWDL_UPDATE_MODE_FULL.
    bool segmented; //!< The segmented image download is supported. Equivalent to
                    //!< FWDL_UPDATE_MODE_SEGMENTED.
    bool deferred; //!< Deferred download mode and the activate command is supported.
                   //!< Equivalent to FWDL_UPDATE_MODE_DEFERRED and
                   //!< FWDL_UPDATE_MODE_ACTIVATE.
    bool deferredSelectActivation; //!< SAS Only! Deferred activation mode is supported where
                                   //!< activation events are configurable. (SPC mode Dh).
    bool seagateDeferredPowerCycleActivate; //!< Seagate-specific deferred power cycle
                                             //!< activation support. This is for pre-ACS-3
                                             //!< devices with certain firmwares that supported
                                             //!< FWDL_UPDATE_MODE_SEGMENTED as a deferred
                                             //!< download where the only activation event is
                                             //!< a power cycle.
    bool firmwareDownloadDMACommandSupported; //!< The firmware download DMA command is
                                               //!< supported. Applicable to ATA only.
    bool scsiInfoPossiblyIncomplete; //!< The SCSI information may be incomplete. This may
                                     //!< happen on older SCSI/SAS devices where it is not
                                     //!< possible to confirm the supported download modes
                                     //!< through standardized means.
    bool deferredPowerCycleActivationSupported; //!< Deferred power cycle activation is
                                                 //!< supported. SATA will always set this to
                                                 //!< true.
    bool deferredHardResetActivationSupported; //!< Deferred hard reset activation is supported.
                                                //!< SAS only.
    bool deferredVendorSpecificActivationSupported; //!< Deferred vendor-specific activation
                                                     //!< is supported. SAS only.
    uint32_t minSegmentSize; //!< \deprecated Use minSegmentSizeBytes instead. Minimum segment
                             //!< size in 512B blocks. May not be accurate for SAS - the SCSI
                             //!< paths historically stored raw byte values here. 0 means there
                             //!< is no minimum.
    uint32_t maxSegmentSize; //!< \deprecated Use maxSegmentSizeBytes instead. Maximum segment
                             //!< size in 512B blocks. May not be accurate for SAS - the SCSI
                             //!< paths historically stored raw byte values here. All F's means
                             //!< there is no maximum.
    uint16_t recommendedSegmentSize; //!< Recommended segment size in 512B blocks (ATA/NVMe
                                     //!< only).
    uint8_t driveOffsetBoundary; //!< Drive offset boundary. This is 2^<value>.
    uint32_t driveOffsetBoundaryInBytes; //!< Drive offset boundary in bytes. This is the
                                         //!< bytes value from the power-of-2 calculation in
                                         //!< the comment above.
    eDownloadMode recommendedDownloadMode; //!< The recommended firmware update mode for this
                                           //!< device and the OS currently in use. V1 used the
                                           //!< legacy eDownloadMode enum.
    SCSIMicrocodeActivation codeActivation; //!< SAS Only field that describes how it handles
                                             //!< the activation of new microcode on FULL and
                                             //!< Segmented modes.
    eMLU multipleLogicalUnitsAffected; //!< Only set for multi-lun devices (SAS). NVMe also
                                       //!< sets this since firmware updates affect all
                                       //!< namespaces on the controller.
    firmwareSlotInfo firmwareSlotInfo; //!< NVMe firmware slot info. May be unused on SAS/SATA
                                       //!< or populate only a couple fields since these
                                       //!< interfaces do not support multiple firmware slots.
} supportedDLModesV1, *ptrSupportedDLModesV1;

#define SUPPORTED_FWDL_MODES_VERSION_V2 2

#define FWDL_MODES_SUPPORTED_VERSION_V3 3

// Frozen version 3 layout, before the SCSI microcode-status fields were added.
typedef struct s_fwdlSupportedModesV3
{
    size_t size;
    uint32_t version;
    bool downloadMicrocodeSupported;
    bool fullBuffer;
    bool temporaryFullBuffer;
    bool segmented;
    bool temporarySegmented;
    bool deferred;
    bool deferredSelectActivation;
    bool activateDeferred;
    bool seagateDeferredPowerCycleActivate;
    bool firmwareDownloadDMACommandSupported;
    bool scsiInfoPossiblyIncomplete;
    bool deferredPowerCycleActivationSupported;
    bool deferredHardResetActivationSupported;
    bool deferredVendorSpecificActivationSupported;
    bool writeBuffer16Supported;
    uint8_t reservedByte;
    uint32_t minSegmentSizeBytes;
    uint32_t maxSegmentSizeBytes;
    uint32_t recommendedTransferSizeBytes;
    uint32_t driveOffsetBoundaryInBytes;
    eFirmwareUpdateMode recommendedDownloadMode;
    SCSIMicrocodeActivation codeActivation;
    eMLU multipleLogicalUnitsAffected;
    firmwareSlotInfo firmwareSlotInfo;
    uint8_t padBytes[3];
} fwdlSupportedModesV3;

M_STATIC_ASSERT(offsetof(fwdlSupportedModesV3, padBytes) == offsetof(fwdlSupportedModes, padBytes),
                fwdl_supported_modes_v3_prefix_must_match);
M_STATIC_ASSERT(offsetof(fwdlSupportedModes, additionalMicrocodeStatus) <= sizeof(fwdlSupportedModesV3),
                fwdl_supported_modes_v3_prefix_must_fit);

// The version 2 layout itself now lives in firmware_download.h as supportedDLModes, where it
// is frozen for the legacy by-value segment size selectors. Version 1 and 2 must remain
// byte-identical in memory (only their version stamp and the mode enum type name differ), so
// every layout-size check uses one of the two mirrors and this pins them together.
M_STATIC_ASSERT(sizeof(supportedDLModesV1) == sizeof(supportedDLModes),
               s_supportedDLModesV1_and_supportedDLModes_must_remain_the_same_size);

// The frozen version 3 above is the previous fwdlSupportedModes layout, not the
// removed branch-only supportedDLModes version 3 layout.

// Translation helpers between the frozen legacy layouts and the current fwdlSupportedModes
// layout. The legacy by-value selectors, the legacy in-place fills, and older callers all go
// through these, so the rest of this file only ever touches the current layout.

// The legacy block-unit limit fields are 512B blocks for ATA/NVMe, but the SCSI discovery paths
// historically stored raw byte values in the same fields, so the drive type selects the
// conversion. 0xFFFF is the ATA "not reported" sentinel and maps to the byte sentinels.
static uint32_t fwdl_Legacy_Limit_To_Bytes(uint32_t legacyValue, bool isMax, bool isBlocks)
{
    if (isBlocks && legacyValue == 0xFFFF)
    {
        return isMax ? UINT32_MAX : UINT32_C(0);
    }
    if (!isBlocks)
    {
        return legacyValue; // SCSI paths stored raw bytes
    }
    if (legacyValue == UINT32_MAX) // "no maximum" sentinel, not block data
    {
        return UINT32_MAX;
    }
    return legacyValue * UINT32_C(512);
}

//! \brief Converts a frozen version 1 or 2 structure (identical in-memory layouts, differing
//! only in the mode enum type name whose values are cross-compatible) to the current layout.
//! \details The new capability bools have no legacy source: the temporary-download flags are
//! conservatively false, activateDeferred is true by the historical "if deferred is supported
//! so is activate" assumption, and writeBuffer16Supported is false (no data in those layouts).
static bool fwdl_Import_To_Current(const tDevice* M_NONNULL         device,
                                    ptrFwdlSupportedModes M_NONNULL out,
                                    const void* M_NONNULL         legacy,
                                    size_t                      legacySize)
{
    if (legacySize >= sizeof(fwdlSupportedModesV3) &&
        C_CAST(const fwdlSupportedModesV3*, legacy)->version == FWDL_MODES_SUPPORTED_VERSION_V3 &&
        C_CAST(const fwdlSupportedModesV3*, legacy)->size >= sizeof(fwdlSupportedModesV3))
    {
        M_INITIALIZE_STRUCTURE(out, sizeof(*out));
        M_IGNORE_SAFE_ERRNO_CALL(
            safe_memcpy(out, sizeof(*out), legacy, offsetof(fwdlSupportedModes, additionalMicrocodeStatus)),
            "Version 3 prefix is validated and matches the current layout");
        out->size = sizeof(*out);
        out->version = FWDL_MODES_SUPPORTED_VERSION;
        return true;
    }
    const supportedDLModes* legacyModes = C_CAST(const supportedDLModes*, legacy);
    // The legacy ABI is frozen at the shared V1/V2 size and versions. Larger layouts or
    // newer versions must use the current API instead of relying on forward compatibility.
    if (legacySize != sizeof(supportedDLModesV1) ||
        legacyModes->version < SUPPORTED_FWDL_MODES_VERSION_V1 ||
        legacyModes->version > SUPPORTED_FWDL_MODES_VERSION_V2 ||
        legacyModes->size < sizeof(supportedDLModesV1))
    {
        return false;
    }
    M_INITIALIZE_STRUCTURE(out, sizeof(*out));
    out->version = FWDL_MODES_SUPPORTED_VERSION;
    out->size    = sizeof(fwdlSupportedModes);
    out->downloadMicrocodeSupported          = legacyModes->downloadMicrocodeSupported;
    out->fullBuffer                          = legacyModes->fullBuffer;
    out->temporaryFullBuffer                 = false;
    out->segmented                           = legacyModes->segmented;
    out->temporarySegmented                  = false;
    out->deferred                            = legacyModes->deferred;
    out->deferredSelectActivation            = legacyModes->deferredSelectActivation;
    out->activateDeferred                    = true;
    out->seagateDeferredPowerCycleActivate   = legacyModes->seagateDeferredPowerCycleActivate;
    out->firmwareDownloadDMACommandSupported = legacyModes->firmwareDownloadDMACommandSupported;
    out->scsiInfoPossiblyIncomplete          = legacyModes->scsiInfoPossiblyIncomplete;
    out->deferredPowerCycleActivationSupported     = legacyModes->deferredPowerCycleActivationSupported;
    out->deferredHardResetActivationSupported      = legacyModes->deferredHardResetActivationSupported;
    out->deferredVendorSpecificActivationSupported = legacyModes->deferredVendorSpecificActivationSupported;
    out->writeBuffer16Supported                  = false;

    const bool legacyValueIsBlocks = get_Device_DriveType(device) != SCSI_DRIVE;
    out->minSegmentSizeBytes          =
        fwdl_Legacy_Limit_To_Bytes(legacyModes->minSegmentSize, false, legacyValueIsBlocks);
    out->maxSegmentSizeBytes          =
        fwdl_Legacy_Limit_To_Bytes(legacyModes->maxSegmentSize, true, legacyValueIsBlocks);
    // unlike the min/max fields, recommendedSegmentSize was always written in 512B blocks for
    // every drive type (the base code computed get_fwdl_segment_size() in bytes then divided
    // by 512 before storing it), so it never had the SCSI raw-byte quirk
    out->recommendedTransferSizeBytes = legacyModes->recommendedSegmentSize == UINT16_MAX
                                            ? UINT32_C(0) // "not determinable"
                                            : fwdl_Legacy_Limit_To_Bytes(
                                                  C_CAST(uint32_t, legacyModes->recommendedSegmentSize),
                                                  false, true);
    if (legacyModes->driveOffsetBoundaryInBytes > 0)
    {
        out->driveOffsetBoundaryInBytes = legacyModes->driveOffsetBoundaryInBytes;
    }
    else if (legacyModes->driveOffsetBoundary > 0 && legacyModes->driveOffsetBoundary < 32)
    {
        out->driveOffsetBoundaryInBytes = UINT32_C(1) << legacyModes->driveOffsetBoundary;
    }
    out->recommendedDownloadMode      = C_CAST(eFirmwareUpdateMode, legacyModes->recommendedDownloadMode);
    out->codeActivation               = legacyModes->codeActivation;
    out->multipleLogicalUnitsAffected = legacyModes->multipleLogicalUnitsAffected;
    out->firmwareSlotInfo             = legacyModes->firmwareSlotInfo;
    return true;
}

//! \brief Converts the current layout back to the frozen version 2 layout (identical to
//! version 1 in memory). The limit fields are written in the historical units for the drive
//! type (the SCSI discovery paths stored raw byte values, everything else 512B blocks),
//! mirroring the import conversion; the new capability bools have no legacy destination and
//! are dropped.
static void fwdl_Export_To_Legacy_V2(const tDevice* M_NONNULL         device,
                                     const ptrFwdlSupportedModes M_NONNULL in,
                                     uint32_t                    legacyVersion,
                                     supportedDLModes* M_NONNULL out)
{
    M_INITIALIZE_STRUCTURE(out, sizeof(*out));
    out->size    = sizeof(supportedDLModes);
    out->version = legacyVersion;
    out->downloadMicrocodeSupported          = in->downloadMicrocodeSupported;
    out->fullBuffer                          = in->fullBuffer;
    out->segmented                           = in->segmented;
    out->deferred                            = in->deferred;
    out->deferredSelectActivation            = in->deferredSelectActivation;
    out->seagateDeferredPowerCycleActivate   = in->seagateDeferredPowerCycleActivate;
    out->firmwareDownloadDMACommandSupported = in->firmwareDownloadDMACommandSupported;
    out->scsiInfoPossiblyIncomplete          = in->scsiInfoPossiblyIncomplete;
    out->deferredPowerCycleActivationSupported     = in->deferredPowerCycleActivationSupported;
    out->deferredHardResetActivationSupported      = in->deferredHardResetActivationSupported;
    out->deferredVendorSpecificActivationSupported = in->deferredVendorSpecificActivationSupported;
    // the discovery paths stored these raw byte values in the legacy SCSI fields, so the
    // export keeps raw bytes there (UINT32_MAX is the "no reported maximum" sentinel); all
    // other drive types used 512B blocks
    const bool legacyValueIsBlocks = get_Device_DriveType(device) != SCSI_DRIVE;
    if (legacyValueIsBlocks)
    {
        // UINT32_MAX stays as the "no maximum" sentinel; anything smaller floors to its block count
        out->minSegmentSize = in->minSegmentSizeBytes == UINT32_MAX
                                  ? UINT32_MAX
                                  : in->minSegmentSizeBytes / UINT32_C(512);
        out->maxSegmentSize = in->maxSegmentSizeBytes == UINT32_MAX
                                  ? UINT32_MAX
                                  : in->maxSegmentSizeBytes / UINT32_C(512);
    }
    else
    {
        out->minSegmentSize = in->minSegmentSizeBytes;
        out->maxSegmentSize = in->maxSegmentSizeBytes;
    }
    out->recommendedSegmentSize =
        in->recommendedTransferSizeBytes == 0 ||
                in->recommendedTransferSizeBytes % UINT32_C(512) != 0 ||
                in->recommendedTransferSizeBytes / UINT32_C(512) >= UINT16_MAX
            ? UINT16_MAX
            : C_CAST(uint16_t, in->recommendedTransferSizeBytes / UINT32_C(512));
    out->driveOffsetBoundaryInBytes = in->driveOffsetBoundaryInBytes;
    if (in->driveOffsetBoundaryInBytes > 1 &&
        (in->driveOffsetBoundaryInBytes & (in->driveOffsetBoundaryInBytes - 1)) == 0)
    {
        out->driveOffsetBoundary = C_CAST(uint8_t, log2_power2(in->driveOffsetBoundaryInBytes));
    }
    if (legacyVersion == SUPPORTED_FWDL_MODES_VERSION_V1 &&
        in->recommendedDownloadMode == FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE)
    {
        // version 1 has no deferred-plus-activate mode (eDownloadMode stops at
        // DL_FW_DEFERRED_SELECT_ACTIVATE);
        // Map to what is most similar for that old version of the API
        // Set the recommended mode based on drive capabilities we detected. This is essentially
        // The only 3 modes it would have chosen are deferred, segmented, and full
        if (in->deferred)
        {
            out->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_DEFERRED);
        }
        else if (in->segmented)
        {
            out->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_SEGMENTED);
        }
        else
        {
            out->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_FULL);
        }
    }
    else
    {
        out->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, in->recommendedDownloadMode);
    }
    out->codeActivation               = in->codeActivation;
    out->multipleLogicalUnitsAffected = in->multipleLogicalUnitsAffected;
    out->firmwareSlotInfo             = in->firmwareSlotInfo;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_ATA_Identify_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                  ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    // first check the bits in the identify data
    if ((is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word053)) &&
         le16_to_host(device->drive_info.IdentifyData.ata.Word053) & BIT1) /* this is a validity bit for field 69 */
        && (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word069)) &&
            le16_to_host(device->drive_info.IdentifyData.ata.Word069) & BIT8))
    {
        supportedModes->downloadMicrocodeSupported          = true;
        supportedModes->firmwareDownloadDMACommandSupported = true;
        supportedModes->fullBuffer                          = true;
    }
    if ((is_ATA_Identify_Word_Valid_With_Bits_14_And_15(le16_to_host(device->drive_info.IdentifyData.ata.Word083)) &&
         le16_to_host(device->drive_info.IdentifyData.ata.Word083) & BIT0) ||
        (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word086)) &&
         le16_to_host(device->drive_info.IdentifyData.ata.Word086) & BIT0))
    {
        supportedModes->downloadMicrocodeSupported = true;
        supportedModes->fullBuffer                 = true;
    }
    if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word086)) &&
        le16_to_host(device->drive_info.IdentifyData.ata.Word086) & BIT15) /*words 119, 120 valid*/
    {
        if ((is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word119)) &&
             le16_to_host(device->drive_info.IdentifyData.ata.Word119) & BIT4) ||
            (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word120)) &&
             le16_to_host(device->drive_info.IdentifyData.ata.Word120) & BIT4))
        {
            supportedModes->segmented = true;
        }
    }
    if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word234)))
    {
        supportedModes->minSegmentSizeBytes =
            M_BytesTo2ByteValue(M_Byte1(device->drive_info.IdentifyData.ata.Word234),
                                M_Byte0(device->drive_info.IdentifyData.ata.Word234)) *
            UINT32_C(512);
    }
    else
    {
        supportedModes->minSegmentSizeBytes = UINT32_C(0);
    }
    if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word235)))
    {
        supportedModes->maxSegmentSizeBytes =
            M_BytesTo2ByteValue(M_Byte1(device->drive_info.IdentifyData.ata.Word235),
                                M_Byte0(device->drive_info.IdentifyData.ata.Word235)) *
            UINT32_C(512);
    }
    else
    {
        supportedModes->maxSegmentSizeBytes = UINT32_MAX;
    }
    if (is_Seagate_Family(device) == SEAGATE &&
        is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word243)) &&
        le16_to_host(device->drive_info.IdentifyData.ata.Word243) & BIT12)
    {
        supportedModes->seagateDeferredPowerCycleActivate     = true;
        supportedModes->deferredPowerCycleActivationSupported = true;
    }
    if (supportedModes->downloadMicrocodeSupported)
    {
        supportedModes->driveOffsetBoundaryInBytes          = LEGACY_DRIVE_SEC_SIZE;
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_ATA_ID_Data_Log_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                     ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    // now try reading the supported capabilities page of the identify device data log for the remaining info
    // (deferred download)
    DECLARE_ZERO_INIT_ARRAY(uint8_t, supportedCapabilities, ATA_LOG_PAGE_LEN_BYTES);
    if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_IDENTIFY_DEVICE_DATA,
                                             ATA_ID_DATA_LOG_SUPPORTED_CAPABILITIES, supportedCapabilities,
                                             ATA_LOG_PAGE_LEN_BYTES, 0))
    {
        uint64_t supportedCapabilitiesQword = M_BytesTo8ByteValue(
            supportedCapabilities[15], supportedCapabilities[14], supportedCapabilities[13], supportedCapabilities[12],
            supportedCapabilities[11], supportedCapabilities[10], supportedCapabilities[9], supportedCapabilities[8]);
        uint64_t dlMicrocodeBits = M_BytesTo8ByteValue(
            supportedCapabilities[23], supportedCapabilities[22], supportedCapabilities[21], supportedCapabilities[20],
            supportedCapabilities[19], supportedCapabilities[18], supportedCapabilities[17], supportedCapabilities[16]);
        // this bit should always be set to 1, but doesn't hurt to check
        if (supportedCapabilitiesQword & ATA_ID_DATA_QWORD_VALID_BIT)
        {
            if (supportedCapabilitiesQword & BIT33)
            {
                supportedModes->downloadMicrocodeSupported          = true;
                supportedModes->firmwareDownloadDMACommandSupported = true;
                supportedModes->fullBuffer                          = true;
            }
            if (supportedCapabilitiesQword & BIT14)
            {
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->fullBuffer                 = true;
            }
            if (supportedCapabilitiesQword & BIT3)
            {
                supportedModes->segmented = true;
            }
        }
        if (dlMicrocodeBits & ATA_ID_DATA_QWORD_VALID_BIT)
        {
            if (dlMicrocodeBits & BIT34)
            {
                supportedModes->deferred                              = true;
                supportedModes->deferredPowerCycleActivationSupported = true;
                supportedModes->activateDeferred = true;
            }
            if (dlMicrocodeBits & BIT33)
            {
                supportedModes->fullBuffer = true;
            }
            if (dlMicrocodeBits & BIT32)
            {
                supportedModes->segmented = true;
            }
            const uint32_t maxBlocks = M_BytesTo2ByteValue(M_Byte3(dlMicrocodeBits), M_Byte2(dlMicrocodeBits));
            supportedModes->maxSegmentSizeBytes =
                (supportedModes->downloadMicrocodeSupported && !(maxBlocks > 0 && maxBlocks < 0xFFFF))
                    ? UINT32_MAX
                    : maxBlocks * UINT32_C(512);
            const uint32_t minBlocks = M_BytesTo2ByteValue(M_Byte1(dlMicrocodeBits), M_Byte0(dlMicrocodeBits));
            supportedModes->minSegmentSizeBytes =
                (supportedModes->downloadMicrocodeSupported && !(minBlocks > 0 && minBlocks < 0xFFFF))
                    ? UINT32_C(0)
                    : minBlocks * UINT32_C(512);
        }
        if (supportedModes->downloadMicrocodeSupported)
        {
            supportedModes->driveOffsetBoundaryInBytes = LEGACY_DRIVE_SEC_SIZE;
        }
    }
}

M_PARAM_RO(1)
static bool ata_microcode_pending_activation(const tDevice* M_NONNULL       device)
{
    bool pendingActivation = false;
    DECLARE_ZERO_INIT_ARRAY(uint8_t, currentSettings, ATA_LOG_PAGE_LEN_BYTES);
    if (SUCCESS == send_ATA_Read_Log_Ext_Cmd(device, ATA_LOG_IDENTIFY_DEVICE_DATA,
                                             ATA_ID_DATA_LOG_CURRENT_SETTINGS, currentSettings,
                                             ATA_LOG_PAGE_LEN_BYTES, 0))
    {
        uint64_t currentSettingsQword = M_BytesTo8ByteValue(
            currentSettings[15], currentSettings[14], currentSettings[13], currentSettings[12],
            currentSettings[11], currentSettings[10], currentSettings[9], currentSettings[8]);
        // this bit should always be set to 1, but doesn't hurt to check
        if (currentSettingsQword & ATA_ID_DATA_QWORD_VALID_BIT)
        {
            if (currentSettingsQword & BIT19)
            {
                pendingActivation = true;
            }
        }
    }
    return pendingActivation;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_ATA_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                  ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    get_ATA_Identify_Supported_FWDL_Modes(device, supportedModes);
    get_ATA_ID_Data_Log_Supported_FWDL_Modes(device, supportedModes);
    supportedModes->firmwareSlotInfo.firmwareSlotInfoValid = true;
    supportedModes->firmwareSlotInfo.activeSlot            = 1;
    supportedModes->firmwareSlotInfo.nextSlotToBeActivated = ata_microcode_pending_activation(device) == true ? 1 : 0;
    supportedModes->firmwareSlotInfo.numberOfSlots = 1;
    if (safe_strlen(return_Device_Child_Product_Revision(device)) > 0)
    {
        if (0 != safe_strcpy(supportedModes->firmwareSlotInfo.slotRevisionInfo[0].revision, 9,
                                     return_Device_Child_Product_Revision(device)))
        {
            print_str("Error: failed to copy firmware slot revision during firmware download.\n");
            return MEMORY_FAILURE;
        }
    }
    else if (0 != safe_strcpy(supportedModes->firmwareSlotInfo.slotRevisionInfo[0].revision, 9,
                                     return_Device_Product_Revision(device)))
    {
        print_str("Error: failed to copy firmware slot revision during firmware download.\n");
        return MEMORY_FAILURE;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_NVMe_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                   ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oacs) & BIT2)
    {
        supportedModes->downloadMicrocodeSupported = true;
        supportedModes->deferred                   = true;
        // NVMe firmware images are activated with the commit action
        supportedModes->activateDeferred = true;
        supportedModes->multipleLogicalUnitsAffected =
            MLU_AFFECTS_ALL_LU; // Firmware affects all namespaces attached to the controller
        // byte 260
        // BIT0 = firmware slot 1 is read only
        // BITS 3:1 = number of supported firmware slots
        // BIT4 = firmware activation without a reset
        // byte 319 - update granularity
        uint32_t updateGranularity = device->drive_info.IdentifyData.nvme.ctrl.fwug;
        // NVMe reports transfer limits in bytes (via update granularity); no reported max
        supportedModes->driveOffsetBoundaryInBytes = updateGranularity * 4096;
        supportedModes->minSegmentSizeBytes        = UINT32_C(0);
        supportedModes->maxSegmentSizeBytes        = UINT32_MAX;
        if (updateGranularity == 0xFF)
        {
            // no granularity limits
            // 4 because of DWords, the smallest unit for the NVMe command
            supportedModes->driveOffsetBoundaryInBytes = 4;
        }
        else if (updateGranularity > 0)
        {
            supportedModes->minSegmentSizeBytes = supportedModes->driveOffsetBoundaryInBytes;
            supportedModes->maxSegmentSizeBytes = UINT32_MAX;
        }
        else
        {
            // granularity not provided
            supportedModes->driveOffsetBoundaryInBytes = 4;
            // 4096B assume this is the minimum
            supportedModes->minSegmentSizeBytes = UINT32_C(4096);
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
            if (device->os_info.fwdlIOsupport.fwdlIOSupported)
            {
                // If we got here in Windows, then we need to make sure we follow any default rules MS sets for
                // using their API
                supportedModes->driveOffsetBoundaryInBytes = device->os_info.fwdlIOsupport.payloadAlignment;
                supportedModes->minSegmentSizeBytes        = device->os_info.fwdlIOsupport.payloadAlignment;
            }
#endif // defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
        }
        // Vendor specific info lookup
        uint16_t id = M_BytesTo2ByteValue(device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 9],
                                          device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 8]);
        if (id == 0xFE19)
        {
            // maximum transfer size reported in the same granularity format as FWUG in VS byte 3082
            supportedModes->maxSegmentSizeBytes =
                M_STATIC_CAST(uint32_t, device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 10]) *
                UINT32_C(4096);
        }
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
        if (device->os_info.fwdlIOsupport.fwdlIOSupported)
        {
            // If Windows, then we need to make sure we don't break their rules.-TJE
            // clamp to the API max, preserving the UINT32_MAX "no maximum" sentinel
            if (supportedModes->maxSegmentSizeBytes != UINT32_MAX &&
                supportedModes->maxSegmentSizeBytes > device->os_info.fwdlIOsupport.maxXferSize)
            {
                supportedModes->maxSegmentSizeBytes = device->os_info.fwdlIOsupport.maxXferSize;
            }
        }
#endif // defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
        supportedModes->firmwareSlotInfo.activateWithoutAResetSupported =
            device->drive_info.IdentifyData.nvme.ctrl.frmw & BIT4;
        supportedModes->firmwareSlotInfo.numberOfSlots =
            get_bit_range_uint8(device->drive_info.IdentifyData.nvme.ctrl.frmw, 3, 1);
        supportedModes->firmwareSlotInfo.slot1ReadOnly = device->drive_info.IdentifyData.nvme.ctrl.frmw & BIT0;
        // read the firmware log for more information
        DECLARE_ZERO_INIT_ARRAY(uint8_t, firmwareLog, 512);
        nvmeGetLogPageCmdOpts firmwareLogOpts;
        M_INITIALIZE_STRUCTURE(&firmwareLogOpts, sizeof(nvmeGetLogPageCmdOpts));
        firmwareLogOpts.addr    = firmwareLog;
        firmwareLogOpts.dataLen = 512;
        firmwareLogOpts.lid     = 3;
        firmwareLogOpts.nsid    = 0;
        if (SUCCESS == nvme_Get_Log_Page(device, &firmwareLogOpts))
        {
            supportedModes->firmwareSlotInfo.firmwareSlotInfoValid = true;
            supportedModes->firmwareSlotInfo.activeSlot            = get_bit_range_uint8(firmwareLog[0], 2, 0);
            supportedModes->firmwareSlotInfo.nextSlotToBeActivated = get_bit_range_uint8(firmwareLog[0], 6, 4);
            // set the firmware revision in each slot
            for (uint32_t slotIter = UINT32_C(0), offset = UINT32_C(8);
                 slotIter < supportedModes->firmwareSlotInfo.numberOfSlots &&
                 slotIter < MAXIMUM_FIRMWARE_SLOTS /*max of 7 slots in spec and structure*/ && offset < UINT32_C(512);
                 ++slotIter, offset += UINT32_C(8))
            {
                if (0 != safe_memcpy(supportedModes->firmwareSlotInfo.slotRevisionInfo[slotIter].revision, 9,
                                     &firmwareLog[offset], 8))
                {
                    print_str("Error: failed to copy firmware slot revision during firmware download.\n");
                    return MEMORY_FAILURE;
                }
                supportedModes->firmwareSlotInfo.slotRevisionInfo[slotIter].revision[8] = '\0';
            }
        }
    }
    /*
    //NOTE: This is the code that was previously for when running in SCSI translation, but showed up as an NVMe
    drive. It probably wasn't used and falling into the next case will be ok. Keeping it as a comment for now -
    TJE
    //running in SCSI translation mode, so only set full & deferred download modes
    supportedModes->downloadMicrocodeSupported = true;
    supportedModes->fullBuffer = true;
    supportedModes->deferred = true;
    supportedModes->minSegmentSize = 0;
    supportedModes->maxSegmentSize = UINT32_MAX;
    //need to set the offset requirement...for now I'm setting the minimum the NVMe spec says can be
    reported...should be OK...-TJE supportedModes->driveOffsetBoundaryInBytes = 4096;//4Kb is the minimum
    specified in the NVMe specification that the drive may conform to..this should be good enough for the
    translation. supportedModes->driveOffsetBoundary = 12;//power of 2
    */
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Ext_Inq_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                           ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues ret    = SUCCESS;
    uint8_t* extendedInq = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(VPD_EXTENDED_INQUIRY_LEN, sizeof(uint8_t),
                                                                            get_Device_IO_Minimum_Alignment(device)));
    if (extendedInq != M_NULLPTR)
    {
        ret = scsi_Inquiry(device, extendedInq, VPD_EXTENDED_INQUIRY_LEN, EXTENDED_INQUIRY_DATA, true, false);
        if (SUCCESS == ret)
        {
            if (extendedInq[12] & BIT7)
            {
                supportedModes->deferredPowerCycleActivationSupported = true;
            }
            if (extendedInq[12] & BIT6)
            {
                supportedModes->deferredHardResetActivationSupported = true;
            }
            if (extendedInq[12] & BIT5)
            {
                supportedModes->deferredVendorSpecificActivationSupported = true;
            }
            supportedModes->codeActivation = C_CAST(SCSIMicrocodeActivation, get_bit_range_uint8(extendedInq[4], 7, 6));
            if (extendedInq[12] & BIT4) // dms valid
            {
                supportedModes->downloadMicrocodeSupported = true;
                // bit 7 = dm_md_4 - temporary full download
                supportedModes->temporaryFullBuffer = M_ToBool(extendedInq[19] & BIT7);
                // bit 6 = dm_md_5
                supportedModes->fullBuffer          = M_ToBool(extendedInq[19] & BIT6);
                // bit 5 = dm_md_6 - segmented temporary download
                supportedModes->temporarySegmented = M_ToBool(extendedInq[19] & BIT5);
                // bit 4 = dm_md_7
                supportedModes->segmented  = M_ToBool(extendedInq[19] & BIT4);
                // bit 3 = dm_md_d - deferred, select activation
                supportedModes->deferredSelectActivation = M_ToBool(extendedInq[19] & BIT3);
                // bit 2 = dm_md_e - deferred
                supportedModes->deferred = M_ToBool(extendedInq[19] & BIT2);
                // bit 1 = dm_md_f - activate deferred code; only meaningful when deferred
                supportedModes->activateDeferred = M_ToBool(extendedInq[19] & BIT1);
            }
            else
            {
                ret = NOT_SUPPORTED;
            }
        }
        safe_free_aligned_core(C_CAST(void**, &extendedInq)); // PRH valgrind check
    }
    else
    {
        ret = MEMORY_FAILURE;
    }
    return ret;
}

#define REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH UINT32_C(4)

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                                       ptrFwdlSupportedModes M_NONNULL supportedModes,
                                                                       uint32_t* M_NULLABLE writeBuffer10Modes,
                                                                       uint32_t* M_NULLABLE writeBuffer16Modes)
{
    eReturnValues ret = SUCCESS;
    // else try requesting all supported OPs and parse that information??? It could be report all is
    // supported, but other modes are not
    uint32_t reportAllOPsLength = REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH;
    uint8_t* reportAllOPs       = M_REINTERPRET_CAST(
        uint8_t*, safe_calloc_aligned(reportAllOPsLength, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
    if (reportAllOPs != M_NULLPTR)
    {
        ret = scsi_Report_Supported_Operation_Codes(device, false, REPORT_ALL, 0, 0, reportAllOPsLength, reportAllOPs);
        if (SUCCESS == ret)
        {
            // get the full length, then reallocate and reread
            reportAllOPsLength =
                M_BytesTo4ByteValue(reportAllOPs[0], reportAllOPs[1], reportAllOPs[2], reportAllOPs[3]);
            if (reportAllOPsLength == 0 || reportAllOPsLength >= SCSI_REPORT_ALL_OPS_MAX_LENGTH)
            {
                ret = FAILURE;
                supportedModes->scsiInfoPossiblyIncomplete = true;
                safe_free_aligned(&reportAllOPs);
                return ret;
            }
            reportAllOPsLength += REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH;
            safe_free_aligned(&reportAllOPs);
            reportAllOPs = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(reportAllOPsLength, sizeof(uint8_t),
                                                                            get_Device_IO_Minimum_Alignment(device)));
            if (reportAllOPs != M_NULLPTR)
            {
                ret = scsi_Report_Supported_Operation_Codes(device, false, REPORT_ALL, 0, 0,
                                                            reportAllOPsLength, reportAllOPs);
                if (SUCCESS == ret)
                {
                    // loop through the data and check for the commands and service actions we
                    // are interested in.
                    uint32_t supportedCmdsIter   = UINT32_C(4);
                    uint16_t cmdDescriptorLength = UINT16_C(8);
                    const uint32_t reportedLength =
                        M_BytesTo4ByteValue(reportAllOPs[0], reportAllOPs[1], reportAllOPs[2], reportAllOPs[3]);
                    if (reportedLength == 0 ||
                        reportedLength > reportAllOPsLength - REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH)
                    {
                        ret = FAILURE;
                    }
                    const uint32_t supportedCmdsLength = ret == SUCCESS
                        ? reportedLength + REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH
                        : REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH;
                    for (uint32_t pos = REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH;
                         ret == SUCCESS && pos < supportedCmdsLength;)
                    {
                        const uint32_t remaining = supportedCmdsLength - pos;
                        if (remaining < UINT32_C(8))
                        {
                            ret = FAILURE;
                            break;
                        }
                        const uint32_t descriptorLength = (reportAllOPs[pos + 5] & BIT1) ? 20 : 8;
                        if (remaining < descriptorLength)
                        {
                            ret = FAILURE;
                            break;
                        }
                        pos += descriptorLength;
                    }
                    if (ret != SUCCESS)
                    {
                        supportedModes->scsiInfoPossiblyIncomplete = true;
                    }
                    for (; ret == SUCCESS && supportedCmdsIter < supportedCmdsLength;
                         supportedCmdsIter += cmdDescriptorLength)
                    {
                        uint8_t  operationCode      = reportAllOPs[supportedCmdsIter];
                        uint16_t serviceAction      = M_BytesTo2ByteValue(reportAllOPs[supportedCmdsIter + 2],
                                                                          reportAllOPs[supportedCmdsIter + 3]);
                        bool     serviceActionValid = M_ToBool(reportAllOPs[supportedCmdsIter + 5] & BIT0);
                        eMLU     mlu = C_CAST(eMLU, get_bit_range_uint8(reportAllOPs[supportedCmdsIter + 5], 5, 4));
                        cmdDescriptorLength = (reportAllOPs[supportedCmdsIter + 5] & BIT1) ? 20 : 8;
                        if (operationCode == WRITE_BUFFER_CMD && writeBuffer10Modes != M_NULLPTR)
                        {
                            *writeBuffer10Modes |= BIT31;
                        }
                        if (serviceActionValid && serviceAction < 32)
                        {
                            if (operationCode == WRITE_BUFFER_CMD && writeBuffer10Modes != M_NULLPTR)
                            {
                                *writeBuffer10Modes |= UINT32_C(1) << serviceAction;
                            }
                            else if (operationCode == WRITE_BUFFER_16_CMD && writeBuffer16Modes != M_NULLPTR)
                            {
                                *writeBuffer16Modes |= UINT32_C(1) << serviceAction;
                            }
                        }
                        switch (operationCode)
                        {
                        case READ_BUFFER_CMD:
                            if (serviceActionValid && serviceAction == SCSI_RB_READ_MICROCODE_STATUS)
                            {
                                supportedModes->additionalMicrocodeStatus = true;
                            }
                            break;
                        case WRITE_BUFFER_CMD:
                        case WRITE_BUFFER_16_CMD:
                            if (serviceActionValid)
                            {
                                if (operationCode == WRITE_BUFFER_16_CMD &&
                                    (serviceAction == SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE ||
                                     serviceAction == SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE ||
                                     serviceAction == SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE ||
                                     serviceAction == SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE ||
                                     serviceAction == SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER ||
                                     serviceAction == SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER ||
                                     serviceAction == SCSI_WB_ACTIVATE_DEFERRED_MICROCODE))
                                {
                                    supportedModes->writeBuffer16Supported = true;
                                }
                                switch (serviceAction)
                                {
                                case SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported = true;
                                    supportedModes->temporaryFullBuffer        = true;
                                    // Temp microcode downloads do not save, so no segment size limits apply
                                    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                                    supportedModes->minSegmentSizeBytes = UINT32_C(0);
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported   = true;
                                    supportedModes->fullBuffer                   = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported = true;
                                    supportedModes->temporarySegmented = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported = true;
                                    supportedModes->segmented                  = true;
                                    // In this format there are no transfer size limits reported, so
                                    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                                    supportedModes->minSegmentSizeBytes = UINT32_C(0);
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER:
                                    supportedModes->downloadMicrocodeSupported   = true;
                                    supportedModes->deferredSelectActivation     = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER:
                                    supportedModes->downloadMicrocodeSupported   = true;
                                    supportedModes->deferred                     = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                case SCSI_WB_ACTIVATE_DEFERRED_MICROCODE:
                                    supportedModes->activateDeferred = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                default:
                                    break;
                                }
                            }
                            else if (operationCode == WRITE_BUFFER_CMD)
                            {
                                supportedModes->downloadMicrocodeSupported = true;
                                supportedModes->scsiInfoPossiblyIncomplete = true;
                                // setting segmented and full buffer download modes in here
                                // because they SHOULD work on the products we care about
                                // supporting.
                                supportedModes->fullBuffer = true;
                                if (device->drive_info.scsiVersion > 2) // SPC added segmented. Earlier products only
                                                                        // supported full buffer
                                {
                                    supportedModes->segmented = true;
                                }
                            }
                            break;
                        default:
                            break;
                        }
                    }
                }
                else
                {
                    supportedModes->scsiInfoPossiblyIncomplete = true;
                }
            }
            else
            {
                ret = MEMORY_FAILURE;
            }
        }
        else
        {
            supportedModes->scsiInfoPossiblyIncomplete = true;
            // NVMe needs some special case here
            if (strncmp(device->drive_info.T10_vendor_ident, "NVMe", 4) == 0)
            {
                supportedModes->deferred                   = true;
                supportedModes->activateDeferred           = true;
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->fullBuffer                 = true;
                supportedModes->scsiInfoPossiblyIncomplete =
                    false; // setting this since we know it's NVMe, so we're pretty sure that this is
                           // what we'll have from SCSI translation
                supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                supportedModes->minSegmentSizeBytes = UINT32_C(0);
                supportedModes->multipleLogicalUnitsAffected = MLU_AFFECTS_ALL_LU;
            }
            else
            {
                supportedModes->downloadMicrocodeSupported = true; // set this to on so we return good status...
                supportedModes->scsiInfoPossiblyIncomplete = true;
                // Setting supported stuff below even though we don't know for sure...should be safe
                // enough.
                supportedModes->fullBuffer     = true;
                supportedModes->segmented      = true;
                supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                supportedModes->minSegmentSizeBytes = UINT32_C(0);
            }
        }
        safe_free_aligned(&reportAllOPs);
    }
    else
    {
        ret = MEMORY_FAILURE;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Report_Op_Codes_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                                   ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues                ret = SUCCESS;
    scsiOperationCodeInfoRequest writeBufSupReq;
    M_INITIALIZE_STRUCTURE(&writeBufSupReq, sizeof(scsiOperationCodeInfoRequest));
    writeBufSupReq.operationCode      = WRITE_BUFFER_CMD;
    writeBufSupReq.serviceActionValid = true;
    writeBufSupReq.serviceAction      = SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE;
    eSCSICmdSupport writeBufSupport   = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
    if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
    {
        if (writeBufSupReq.requestRetriedWithoutSA)
        {
            supportedModes->scsiInfoPossiblyIncomplete = true;
            // try to look at the mode bit field and determine which modes are supported...
            uint8_t mode = writeBufSupReq.cdbUsageData[1] & 0x1F; // byte 1 of the write buffer cdb
                                                                  // itself
            if ((mode & 0x07) == 0x07)
            {
                // full and segmented supported
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->fullBuffer                 = true;
                supportedModes->segmented                  = true;
            }
            else if (mode & BIT2) // we'll just say full only...no really good way to do this honestly
            {
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->fullBuffer                 = true;
            }
            // TODO: Do not infer transfer limits from CDB usage bitmaps. Use the offset
            // boundary and WRITE BUFFER(10) field limit, and revisit when WRITE BUFFER(16) is used.
            // WRITE BUFFER lengths are raw byte values (never 512B block counts)
            uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6], writeBufSupReq.cdbUsageData[7],
                                                  writeBufSupReq.cdbUsageData[8]);
            // the minimum is the lowest set bit of the reported maximum; scan a copy so the
            // original maximum value is preserved (shifting length in place would destroy it)
            uint32_t lengthForMin = length;
            uint32_t minBits      = UINT32_C(0);
            while (lengthForMin != 0 && (lengthForMin & BIT0) == 0)
            {
                lengthForMin >>= 1;
                ++minBits;
            }
            if (length == UINT32_C(0xFFFFFF) || length == 0)
            {
                supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                supportedModes->minSegmentSizeBytes = UINT32_C(0);
            }
            else
            {
                // the minimum is the lowest non-zero bit of the reported maximum
                supportedModes->maxSegmentSizeBytes = length;
                supportedModes->minSegmentSizeBytes = 1 << minBits;
            }
        }
        else
        {
            supportedModes->downloadMicrocodeSupported   = true;
            supportedModes->fullBuffer                   = true;
            supportedModes->multipleLogicalUnitsAffected = C_CAST(eMLU, writeBufSupReq.multipleLogicalUnits);
            // request more service actions since this worked
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->segmented = true;
                // set the min/max segment size from the cmd information bitfield
                // WRITE BUFFER lengths are raw byte values (never 512B block counts)
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6],
                                                      writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                // the minimum is the lowest set bit of the reported maximum; scan a copy so the
                // original maximum value is preserved (shifting length in place would destroy it)
                uint32_t lengthForMin = length;
                uint32_t minBits      = UINT32_C(0);
                while (lengthForMin != 0 && (lengthForMin & BIT0) == 0)
                {
                    lengthForMin >>= 1;
                    ++minBits;
                }
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                    supportedModes->minSegmentSizeBytes = UINT32_C(0);
                }
                else
                {
                    // the minimum is the lowest non-zero bit of the reported maximum
                    supportedModes->maxSegmentSizeBytes = length;
                    supportedModes->minSegmentSizeBytes = 1 << minBits;
                }
            }
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->temporarySegmented = true;
            }
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->deferred = true;
                // set the min/max segment size from the cmd information bitfield
                // WRITE BUFFER lengths are raw byte values (never 512B block counts)
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6],
                                                      writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                // the minimum is the lowest set bit of the reported maximum; scan a copy so the
                // original maximum value is preserved (shifting length in place would destroy it)
                uint32_t lengthForMin = length;
                uint32_t minBits      = UINT32_C(0);
                while (lengthForMin != 0 && (lengthForMin & BIT0) == 0)
                {
                    lengthForMin >>= 1;
                    ++minBits;
                }
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                    supportedModes->minSegmentSizeBytes = UINT32_C(0);
                }
                else
                {
                    // the minimum is the lowest non-zero bit of the reported maximum
                    supportedModes->maxSegmentSizeBytes = length;
                    supportedModes->minSegmentSizeBytes = 1 << minBits;
                }
            }
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->deferredSelectActivation = true;
                // set the min/max segment size from the cmd information bitfield
                // WRITE BUFFER lengths are raw byte values (never 512B block counts)
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6],
                                                      writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                // the minimum is the lowest set bit of the reported maximum; scan a copy so the
                // original maximum value is preserved (shifting length in place would destroy it)
                uint32_t lengthForMin = length;
                uint32_t minBits      = UINT32_C(0);
                while (lengthForMin != 0 && (lengthForMin & BIT0) == 0)
                {
                    lengthForMin >>= 1;
                    ++minBits;
                }
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
                    supportedModes->minSegmentSizeBytes = UINT32_C(0);
                }
                else
                {
                    // the minimum is the lowest non-zero bit of the reported maximum
                    supportedModes->maxSegmentSizeBytes = length;
                    supportedModes->minSegmentSizeBytes = 1 << minBits;
                }
            }
            writeBufSupReq.serviceAction = SCSI_WB_ACTIVATE_DEFERRED_MICROCODE;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->activateDeferred = true;
            }
        }
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_SCSI_ReadBuffer_FWDL_Boundary(const tDevice* M_NONNULL       device,
                                              ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    DECLARE_ZERO_INIT_ARRAY(uint8_t, offsetReq, 4);
    if (SUCCESS == scsi_Read_Buffer(device, 0x03, 0, 0, 4, offsetReq))
    {
        const uint8_t boundaryPower = offsetReq[0];
        if (boundaryPower >= 32)
        {
            supportedModes->driveOffsetBoundaryInBytes = 0;
        }
        else
        {
            supportedModes->driveOffsetBoundaryInBytes = UINT32_C(1) << boundaryPower;
        }
    }
    else
    {
        // assume 512B boundaries unless vendor ID is NVMe, in which case assume 4k
        if (strncmp(device->drive_info.T10_vendor_ident, "NVMe", 4) == 0)
        {
            supportedModes->driveOffsetBoundaryInBytes = UINT32_C(4096);
        }
        else
        {
            supportedModes->driveOffsetBoundaryInBytes = LEGACY_DRIVE_SEC_SIZE;
        }
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_Seagate_SCSI_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                  ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    // The code below is Seagate specific...should this be in Seagate Operations? - TJE
    eSeagateFamily family = is_Seagate_Family(device);
    if ((family == SEAGATE || family == SEAGATE_VENDOR_A) && supportedModes->scsiInfoPossiblyIncomplete)
    {
        uint8_t* c3VPD = M_REINTERPRET_CAST(
            uint8_t*, safe_calloc_aligned(255, sizeof(uint8_t), get_Device_IO_Minimum_Alignment(device)));
        if (c3VPD != M_NULLPTR)
        {
            // If the drive is a Seagate SCSI drive, then try reading the C3 mode page which is Seagate specific
            // for the supported features
            if (SUCCESS == scsi_Inquiry(device, c3VPD, 255, 0xC3, true, false))
            {
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->scsiInfoPossiblyIncomplete =
                    false; // turning this off because if we read this page we SHOULD know it's capabilities
                supportedModes->fullBuffer = true;
                // byte 63  bit7 = QNR
                if (supportedModes->driveOffsetBoundaryInBytes != 0 && (c3VPD[63] & BIT6))
                {
                    supportedModes->segmented = true;
                }
                // DO NOT turn the flag to false. It should already be false. If it was set to true, then the
                // drive has already reported it supports this mode some other way.
                if (supportedModes->driveOffsetBoundaryInBytes != 0 && (c3VPD[82] & BIT6))
                {
                    supportedModes->deferred = true;
                    supportedModes->activateDeferred          = true;
                }
                // DO NOT turn the flag to false. It should already be false. If it was set to true, then the
                // drive has already reported it supports this mode some other way.
            }
        }
        safe_free_aligned(&c3VPD);
    }
}

M_PARAM_RO(1)
static bool scsi_microcode_pending_activation(const tDevice* M_NONNULL device)
{
    DECLARE_ZERO_INIT_ARRAY(uint8_t, sensedata, SPC3_SENSE_LEN);

    scsi_Request_Sense_Cmd(device, false, sensedata, SPC3_SENSE_LEN);

    senseDataFields fields;
    M_INITIALIZE_STRUCTURE(&fields, sizeof(senseDataFields));

    get_Sense_Data_Fields(sensedata, SPC3_SENSE_LEN, &fields);

    if (fields.scsiStatusCodes.asc == 0x00 && fields.scsiStatusCodes.ascq == 0x22)
    {
        return true;
    }

    return false;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                   ptrFwdlSupportedModes M_NONNULL supportedModes,
                                                   fwdlSCSICommandModes* M_NULLABLE scsiModes)
{
    eReturnValues ret = SUCCESS;
    uint32_t reportedWriteBuffer10Modes = 0;
    uint32_t reportedWriteBuffer16Modes = 0;
    bool reportAllAttempted = false;
    bool reportAllValid = false;
    bool reportAllInfoPossiblyIncomplete = false;
    supportedModes->minSegmentSizeBytes = UINT32_C(0);
    supportedModes->maxSegmentSizeBytes = UINT32_MAX;
    // before trying all the code below, look at the extended inquiry data page so see if the download modes are
    // supported or not.
    ret = get_SCSI_Ext_Inq_Supported_FWDL_Modes(device, supportedModes);

    // PMC 8070 fails this command for some unknown reason even if a drive supports it, so skip these requests
    // when this hack is set.-TJE
    if (ret != SUCCESS && !device->drive_info.passThroughHacks.scsiHacks.noReportSupportedOperations)
    {
        ret = get_SCSI_Report_Op_Codes_Supported_FWDL_Modes(device, supportedModes);
        if (ret != SUCCESS)
        {
            reportAllAttempted = true;
            ret = get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(device, supportedModes,
                                                                    &reportedWriteBuffer10Modes,
                                                                    &reportedWriteBuffer16Modes);
            reportAllValid = ret == SUCCESS;
        }
    }
    bool fullBufferReported = supportedModes->fullBuffer && !supportedModes->scsiInfoPossiblyIncomplete;
    if (!device->drive_info.passThroughHacks.scsiHacks.noReportSupportedOperations)
    {
        if (!reportAllAttempted)
        {
            fwdlSupportedModes reported;
            M_INITIALIZE_STRUCTURE(&reported, sizeof(reported));
            const eReturnValues reportRet = get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(
                device, &reported, &reportedWriteBuffer10Modes, &reportedWriteBuffer16Modes);
            if (reportRet == MEMORY_FAILURE)
            {
                return reportRet;
            }
            if (reportRet == SUCCESS)
            {
                reportAllValid = true;
                reportAllInfoPossiblyIncomplete = reported.scsiInfoPossiblyIncomplete;
                supportedModes->downloadMicrocodeSupported |= reported.downloadMicrocodeSupported;
                supportedModes->fullBuffer |= reported.fullBuffer;
                supportedModes->temporaryFullBuffer |= reported.temporaryFullBuffer;
                supportedModes->segmented |= reported.segmented;
                supportedModes->temporarySegmented |= reported.temporarySegmented;
                supportedModes->deferred |= reported.deferred;
                supportedModes->deferredSelectActivation |= reported.deferredSelectActivation;
                supportedModes->activateDeferred |= reported.activateDeferred;
                supportedModes->writeBuffer16Supported |= reported.writeBuffer16Supported;
                supportedModes->additionalMicrocodeStatus |= reported.additionalMicrocodeStatus;
            }
        }
        static const eWriteBufferMode writeBuffer16Modes[] = {
            SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE,
            SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE,
            SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER,
            SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER,
            SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE,
            SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE,
            SCSI_WB_ACTIVATE_DEFERRED_MICROCODE
        };
        for (size_t i = 0; i < sizeof(writeBuffer16Modes) / sizeof(writeBuffer16Modes[0]); ++i)
        {
            const eWriteBufferMode mode = writeBuffer16Modes[i];
            bool supported = (reportedWriteBuffer16Modes & (UINT32_C(1) << mode)) != 0;
            if (!supported && device->drive_info.scsiVersion >= SCSI_VERSION_SPC_3)
            {
                scsiOperationCodeInfoRequest request;
                M_INITIALIZE_STRUCTURE(&request, sizeof(request));
                request.operationCode = WRITE_BUFFER_16_CMD;
                request.serviceActionValid = true;
                request.serviceAction = C_CAST(uint16_t, mode);
                const eSCSICmdSupport support = is_SCSI_Operation_Code_Supported(device, &request);
                supported = !request.requestRetriedWithoutSA &&
                            (support == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD ||
                             support == SCSI_CMD_SUPPORT_SUPPORTED_VENDOR_SPECIFIC);
            }
            if (supported)
            {
                reportedWriteBuffer16Modes |= UINT32_C(1) << mode;
                supportedModes->writeBuffer16Supported = true;
                switch (mode)
                {
                case SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE: supportedModes->fullBuffer = true; break;
                case SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE: supportedModes->temporaryFullBuffer = true; break;
                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE: supportedModes->segmented = true; break;
                case SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE: supportedModes->temporarySegmented = true; break;
                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER: supportedModes->deferred = true; break;
                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER:
                    supportedModes->deferredSelectActivation = true;
                    break;
                case SCSI_WB_ACTIVATE_DEFERRED_MICROCODE: supportedModes->activateDeferred = true; break;
                default: break;
                }
                if (mode != SCSI_WB_ACTIVATE_DEFERRED_MICROCODE)
                {
                    supportedModes->downloadMicrocodeSupported = true;
                }
            }
        }
        if (!supportedModes->additionalMicrocodeStatus &&
            device->drive_info.scsiVersion >= SCSI_VERSION_SPC_5)
        {
            scsiOperationCodeInfoRequest request;
            M_INITIALIZE_STRUCTURE(&request, sizeof(request));
            request.operationCode = READ_BUFFER_CMD;
            request.serviceActionValid = true;
            request.serviceAction = SCSI_RB_READ_MICROCODE_STATUS;
            const eSCSICmdSupport support = is_SCSI_Operation_Code_Supported(device, &request);
            supportedModes->additionalMicrocodeStatus =
                !request.requestRetriedWithoutSA &&
                (support == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD ||
                 support == SCSI_CMD_SUPPORT_SUPPORTED_VENDOR_SPECIFIC);
        }
        if (supportedModes->additionalMicrocodeStatus)
        {
            const eReturnValues statusRet = get_SCSI_FWDL_Microcode_Status(device, 0, supportedModes);
            if (statusRet == MEMORY_FAILURE)
            {
                return statusRet;
            }
            if (statusRet != SUCCESS && device->deviceVerbosity > VERBOSITY_QUIET)
            {
                printf("Warning: SCSI microcode status unavailable (status %d).\n", C_CAST(int, statusRet));
            }
        }
    }
    get_SCSI_ReadBuffer_FWDL_Boundary(device, supportedModes);

    fullBufferReported |= ((reportedWriteBuffer10Modes | reportedWriteBuffer16Modes) &
                           (UINT32_C(1) << SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE)) != 0;
    get_Seagate_SCSI_Supported_FWDL_Modes(device, supportedModes);
    supportedModes->scsiInfoPossiblyIncomplete |= reportAllInfoPossiblyIncomplete;
    if (supportedModes->driveOffsetBoundaryInBytes == 0)
    {
        supportedModes->fullBuffer = fullBufferReported;
        supportedModes->segmented = false;
        supportedModes->temporarySegmented = false;
        supportedModes->deferred = false;
        supportedModes->deferredSelectActivation = false;
    }
    if (scsiModes != M_NULLPTR)
    {
        scsiModes->writeBuffer10Modes = reportedWriteBuffer10Modes;
        scsiModes->writeBuffer16Modes = reportedWriteBuffer16Modes;
        scsiModes->reportAllValid = reportAllValid;
    }

    supportedModes->firmwareSlotInfo.firmwareSlotInfoValid = true;
    supportedModes->firmwareSlotInfo.activeSlot            = 1;
    supportedModes->firmwareSlotInfo.nextSlotToBeActivated = scsi_microcode_pending_activation(device) == true ? 1 : 0;
    supportedModes->firmwareSlotInfo.numberOfSlots = 1;
    if (0 != safe_strcpy(supportedModes->firmwareSlotInfo.slotRevisionInfo[0].revision, 9,
                                     return_Device_Product_Revision(device)))
    {
        print_str("Error: failed to copy firmware slot revision during firmware download.\n");
        return MEMORY_FAILURE;
    }


    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues set_Recommended_FWDL_Mode(const tDevice* M_NONNULL       device,
                                               ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    // set the recommended download mode
    if (supportedModes->downloadMicrocodeSupported)
    {
        // this function only ever receives the current layout (eFirmwareUpdateMode values);
        // the old version < 2 eDownloadMode lookup went away with legacy in-place fills
        if (get_Device_DriveType(device) == SCSI_DRIVE && supportedModes->driveOffsetBoundaryInBytes == 0)
        {
            supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_FULL;
        }
        else if ((supportedModes->deferred || supportedModes->deferredSelectActivation) &&
            !get_Hack_SCSI_WriteBuffer_No_Deferred_Download(device))
        {
            // SAS spec says this should ALWAYS be true, but lets handle non-compliant devices gracefully
            if (supportedModes->activateDeferred)
            {
                supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE;
            }
            else if(supportedModes->deferredSelectActivation)
            {
                supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE;
            }
            else
            {
                supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_DEFERRED;
            }
        }
        else if (supportedModes->segmented)
        {
            supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_SEGMENTED;
        }
        else
        {
            // default case for old devices that don't support even segmented mode.
            supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_FULL;
        }
        supportedModes->recommendedTransferSizeBytes = get_fwdl_segment_size_for_microcode_V2(
            device, FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO, supportedModes, UINT32_C(0));
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues fwdl_Discover_Supported_FWDL_Modes(const tDevice* M_NONNULL       device,
                                                        ptrFwdlSupportedModes M_NONNULL supportedModes,
                                                        fwdlSCSICommandModes* M_NULLABLE scsiModes)
{
    supportedModes->additionalMicrocodeStatus = false;
    supportedModes->microcodeStatusValid = false;
    switch (get_Device_DriveType(device))
    {
    case ATA_DRIVE:
        get_ATA_Supported_FWDL_Modes(device, supportedModes);
        break;
    case NVME_DRIVE:
        get_NVMe_Supported_FWDL_Modes(device, supportedModes);
        break;
    case SCSI_DRIVE:
        if (get_SCSI_Supported_FWDL_Modes(device, supportedModes, scsiModes) == MEMORY_FAILURE)
        {
            return MEMORY_FAILURE;
        }
        break;
    default:
        return NOT_SUPPORTED;
    }
    return set_Recommended_FWDL_Mode(device, supportedModes);
}

M_PARAM_RO(1)
M_PARAM_RW(2)
OPENSEA_OPERATIONS_API eReturnValues get_Supported_FWDL_Modes(const tDevice* M_NONNULL device,
                                                              ptrSupportedDLModes M_NONNULL supportedModes)
{
    if (device == M_NULLPTR || supportedModes == M_NULLPTR ||
        supportedModes->size != sizeof(supportedDLModes) ||
        supportedModes->version < SUPPORTED_FWDL_MODES_VERSION_V1 ||
        supportedModes->version > SUPPORTED_FWDL_MODES_VERSION_V2)
    {
        return BAD_PARAMETER;
    }

    fwdlSupportedModes current;
    M_INITIALIZE_STRUCTURE(&current, sizeof(current));
    current.size = sizeof(current);
    current.version = FWDL_MODES_SUPPORTED_VERSION;
    const eReturnValues ret = get_Supported_FWDL_Modes_V2(device, &current);
    if (ret == SUCCESS)
    {
        const uint32_t legacyVersion = supportedModes->version;
        fwdl_Export_To_Legacy_V2(device, &current, legacyVersion, supportedModes);
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
OPENSEA_OPERATIONS_API eReturnValues get_Supported_FWDL_Modes_V2(const tDevice* M_NONNULL       device,
                                                                 ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    // Validate both the current layout size and its version.
    const bool isCurrentLayout = supportedModes != M_NULLPTR &&
                                 supportedModes->size >= sizeof(fwdlSupportedModes) &&
                                 supportedModes->version >= FWDL_MODES_SUPPORTED_VERSION;
    const bool isV3Layout = supportedModes != M_NULLPTR &&
                            supportedModes->size >= sizeof(fwdlSupportedModesV3) &&
                            supportedModes->version == FWDL_MODES_SUPPORTED_VERSION_V3;
    // the frozen legacy version 1 and 2 layouts are byte-identical in memory, so one check covers both
    const bool isLegacyLayout = supportedModes != M_NULLPTR &&
                                supportedModes->size == sizeof(supportedDLModes) &&
                                supportedModes->version >= SUPPORTED_FWDL_MODES_VERSION_V1 &&
                                supportedModes->version <= SUPPORTED_FWDL_MODES_VERSION_V2;

    if (isCurrentLayout)
    {
        const size_t callerSize = supportedModes->size;
        const uint32_t callerVersion = supportedModes->version;
        M_INITIALIZE_STRUCTURE(supportedModes, sizeof(*supportedModes));
        supportedModes->size = callerSize;
        supportedModes->version = callerVersion;
        ret = fwdl_Discover_Supported_FWDL_Modes(device, supportedModes, M_NULLPTR);
    }
    else if (isV3Layout)
    {
        fwdlSupportedModes current;
        M_INITIALIZE_STRUCTURE(&current, sizeof(current));
        current.version = FWDL_MODES_SUPPORTED_VERSION;
        current.size = sizeof(current);
        ret = fwdl_Discover_Supported_FWDL_Modes(device, &current, M_NULLPTR);
        if (ret == SUCCESS)
        {
            current.version = FWDL_MODES_SUPPORTED_VERSION_V3;
            current.size = supportedModes->size;
            M_IGNORE_SAFE_ERRNO_CALL(
                safe_memcpy(supportedModes, supportedModes->size, &current,
                            offsetof(fwdlSupportedModes, additionalMicrocodeStatus)),
                "Caller validated as a version 3 layout");
        }
    }
    else if (isLegacyLayout)
    {
        // discovery only ever fills the current layout; the legacy caller's view is translated
        // back, since the fill paths must not write through a legacy-size structure
        fwdlSupportedModes current;
        M_INITIALIZE_STRUCTURE(&current, sizeof(current));
        current.version = FWDL_MODES_SUPPORTED_VERSION;
        current.size    = sizeof(fwdlSupportedModes);
        ret = fwdl_Discover_Supported_FWDL_Modes(device, &current, M_NULLPTR);
        if (ret == SUCCESS)
        {
            supportedDLModes legacy;
            fwdl_Export_To_Legacy_V2(device, &current, supportedModes->version, &legacy);
            M_IGNORE_SAFE_ERRNO_CALL(safe_memcpy(supportedModes, supportedModes->size, &legacy, sizeof(legacy)),
                                     "Caller validated as a frozen version 1/2 layout, which is exactly this size");
        }
    }
    else
    {
        ret = BAD_PARAMETER;
    }

    return ret;
}

M_PARAM_RO(1)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_Supported_FWDL_Modes(const tDevice* M_NONNULL device,
                                                      ptrSupportedDLModes M_NONNULL supportedModes)
{
    fwdlSupportedModes current;
    if (device == M_NULLPTR || supportedModes == M_NULLPTR ||
        !fwdl_Import_To_Current(device, &current, supportedModes, supportedModes->size))
    {
        print_str("Error: invalid legacy firmware download support information.\n");
        return;
    }
    show_Supported_FWDL_Modes_V2(device, &current);
}

static const char* fwdl_Activated_Microcode_Status_Description(SCSIActivatedMicrocodeStatus status)
{
    switch (status)
    {
    case SCSI_ACTIVATED_MICROCODE_STATUS_NOT_REPORTED: return "Not reported";
    case SCSI_ACTIVATED_MICROCODE_STATUS_VALID: return "Valid";
    case SCSI_ACTIVATED_MICROCODE_STATUS_INVALID: return "Not valid";
    case SCSI_ACTIVATED_MICROCODE_STATUS_NOT_FULL_IMAGE: return "Not a full image";
    default: return "Reserved";
    }
}

static const char* fwdl_Redundant_Microcode_Status_Description(SCSIRedundantMicrocodeStatus status)
{
    switch (status)
    {
    case SCSI_REDUNDANT_MICROCODE_STATUS_NOT_REPORTED: return "Not reported";
    case SCSI_REDUNDANT_MICROCODE_STATUS_VALID_COPY: return "At least one valid copy";
    case SCSI_REDUNDANT_MICROCODE_STATUS_NO_VALID_COPY: return "No valid copy";
    case SCSI_REDUNDANT_MICROCODE_STATUS_NOT_FULL_IMAGE: return "Not a full image";
    default: return "Reserved";
    }
}

static const char* fwdl_Download_Microcode_Status_Description(SCSIDownloadMicrocodeStatus status)
{
    switch (status)
    {
    case SCSI_DOWNLOAD_MICROCODE_STATUS_IDLE: return "No download in progress";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_AWAITING_DATA: return "Download in progress; awaiting data";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_SAVING_FOR_ACTIVATION: return "Saving for activation";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_SAVING_DEFERRED: return "Saving deferred microcode";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_ACTIVATION_NOT_REPORTED:
        return "Deferred download complete; activation events not reported";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_HARD_RESET_OR_POWER_ON:
        return "Deferred download complete; activation after hard reset or power on";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_POWER_ON:
        return "Deferred download complete; activation after power on";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_RESET_POWER_OR_OTHER:
        return "Deferred download complete; activation by command, hard reset, power on, or other event";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_ONLY:
        return "Deferred download complete; activation by command only";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_LU_ONLY_OR_OTHER:
        return "Deferred download complete; activation by command (this logical unit only), hard reset, power on, or other event";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_INVALID_COMMAND_FIELD:
        return "Invalid WRITE BUFFER field; microcode discarded";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_INVALID_IMAGE: return "Invalid image; microcode discarded";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_TIMEOUT: return "Vendor timeout; microcode discarded";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_INTERNAL_ERROR_NO_VALID_IMAGE:
        return "Internal error; no valid persistent image";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_INTERNAL_ERROR_VALID_IMAGE:
        return "Internal error; valid persistent image available";
    case SCSI_DOWNLOAD_MICROCODE_STATUS_ACTIVATION_WITHOUT_DEFERRED_IMAGE:
        return "Activation requested without deferred microcode";
    default:
        if ((status >= SCSI_DOWNLOAD_MICROCODE_STATUS_SES_INTERIM_FIRST &&
             status <= SCSI_DOWNLOAD_MICROCODE_STATUS_SES_INTERIM_LAST) ||
            (status >= SCSI_DOWNLOAD_MICROCODE_STATUS_SES_ERROR_FIRST &&
             status <= SCSI_DOWNLOAD_MICROCODE_STATUS_SES_ERROR_LAST))
        {
            return "Restricted (see SES)";
        }
        if ((status >= SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_NONERROR_FIRST &&
             status <= SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_NONERROR_LAST) ||
            (status >= SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_ERROR_FIRST &&
             status <= SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_ERROR_LAST))
        {
            return "Vendor specific";
        }
        return "Reserved";
    }
}

M_PARAM_RO(1)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_Supported_FWDL_Modes_V2(const tDevice* M_NONNULL       device,
                                                         ptrFwdlSupportedModes M_NONNULL supportedModes)
{
    // Validate both the current layout size and its version.
    const bool isCurrentLayout = supportedModes != M_NULLPTR &&
                                 supportedModes->size >= sizeof(fwdlSupportedModes) &&
                                 supportedModes->version >= FWDL_MODES_SUPPORTED_VERSION;
    const bool isLegacyLayout = supportedModes != M_NULLPTR &&
                                supportedModes->size == sizeof(supportedDLModes) &&
                                supportedModes->version >= SUPPORTED_FWDL_MODES_VERSION_V1 &&
                                supportedModes->version <= SUPPORTED_FWDL_MODES_VERSION_V2;
    const bool isV3Layout = supportedModes != M_NULLPTR &&
                            supportedModes->size >= sizeof(fwdlSupportedModesV3) &&
                            supportedModes->version == FWDL_MODES_SUPPORTED_VERSION_V3;
    fwdlSupportedModes current;

    if (isCurrentLayout)
    {
        current = *supportedModes;
    }
    else if (device == M_NULLPTR || (!isLegacyLayout && !isV3Layout) ||
             !fwdl_Import_To_Current(device, &current, supportedModes, supportedModes->size))
    {
        return;
    }
    {
        print_str("===Download Support information===\n");
        if (get_Device_InterfaceType(device) == USB_INTERFACE ||
            get_Device_InterfaceType(device) == IEEE_1394_INTERFACE)
        {
            printf("Model Number: %s (%s)\n", device->drive_info.bridge_info.childDriveMN,
                   device->drive_info.product_identification);
            printf("Firmware Revision: %s (%s)\n", device->drive_info.bridge_info.childDriveFW,
                   device->drive_info.product_revision);
        }
        else
        {
            printf("Model Number: %s\n", device->drive_info.product_identification);
            printf("Firmware Revision: %s\n", device->drive_info.product_revision);
        }
        print_str("Modes Supported:\n");
        if (current.downloadMicrocodeSupported)
        {
            if (current.fullBuffer)
            {
                print_str("\tFull\n");
            }
            if (current.temporaryFullBuffer)
            {
                print_str("\tTemporary (Full)\n");
            }
            if (current.segmented)
            {
                print_str("\tSegmented");
                if (current.seagateDeferredPowerCycleActivate)
                {
                    print_str(" (requires power cycle to activate code)");
                }
                print_str("\n");
            }
            if (current.temporarySegmented)
            {
                print_str("\tTemporary (Segmented)\n");
            }
            if (current.deferred)
            {
                if (get_Device_DriveType(device) == NVME_DRIVE)
                {
                    print_str("\tDeferred (Requires activation command to activate)\n");
                }
                else
                {
                    print_str("\tDeferred (Requires power cycle or activation command to activate)\n");
                }
            }
            if (current.deferredSelectActivation) // SAS Only
            {
                print_str("\tDeferred - Select activation events\n");
                if (current.deferredPowerCycleActivationSupported ||
                    current.deferredHardResetActivationSupported || current.deferredVendorSpecificActivationSupported)
                {
                    print_str("\t    Supported Activation events:\n");
                    if (current.deferredPowerCycleActivationSupported)
                    {
                        print_str("\t\tPower Cycle\n");
                    }
                    if (current.deferredHardResetActivationSupported)
                    {
                        print_str("\t\tHard Reset\n");
                    }
                    if (current.deferredVendorSpecificActivationSupported)
                    {
                        print_str("\t\tVendor Specific\n");
                    }
                }
            }
            if (!current.activateDeferred)
            {
                print_str("\tNote: deferred mode cannot be activated with a command\n");
            }
            if (current.maxSegmentSizeBytes == UINT32_MAX)
            {
                print_str("Maximum Transfer Size (Bytes): No maximum\n");
            }
            else
            {
                printf("Maximum Transfer Size (Bytes): %" PRIu32 "\n", current.maxSegmentSizeBytes);
            }
            if (current.minSegmentSizeBytes == 0)
            {
                print_str("Minimum Transfer Size (Bytes): No minimum\n");
            }
            else
            {
                printf("Minimum Transfer Size (Bytes): %" PRIu32 "\n", current.minSegmentSizeBytes);
            }
            if (current.recommendedTransferSizeBytes == 0)
            {
                print_str("Recommended Transfer Size (Bytes): Not determinable\n");
            }
            else
            {
                printf("Recommended Transfer Size (Bytes): %" PRIu32 "\n",
                       current.recommendedTransferSizeBytes);
            }
            if (current.writeBuffer16Supported)
            {
                print_str("Write Buffer 16 (64-bit offsets) supported: Yes\n");
            }
            // additional drive requirements
            if (current.driveOffsetBoundaryInBytes == 0)
            {
                print_str("Buffer Offset: Only offset zero is supported\n");
            }
            else
            {
                printf("Buffer Offset required (Bytes): %" PRIu32 "\n", current.driveOffsetBoundaryInBytes);
            }
            switch (current.codeActivation)
            {
            case SCSI_MICROCODE_ACTIVATE_BEFORE_COMMAND_COMPLETION:
                print_str(
                    "Microcode Activation: Activated before completion of final command in write buffer sequence\n");
                break;
            case SCSI_MICROCODE_ACTIVATE_AFTER_EVENT:
                print_str("Microcode Activation: Activated after vendor specific event, power cycle, or hard reset\n");
                break;
            case SCSI_MICROCODE_ACTIVATE_RESERVED:
                print_str("Microcode Activation: Reserved\n");
                break;
            case SCSI_MICROCODE_ACTIVATE_NOT_INDICATED:
            default:
                // don't print anything...
                break;
            }
            /*print_str("Affect on multiple logical units/namespaces: ");
            switch (supportedModes->multipleLogicalUnitsAffected)
            {
            case MLU_NOT_REPORTED:
                print_str("Not reported. Device may not support multiple logical units.\n");
                break;
            case MLU_AFFECTS_ONLY_THIS_UNIT:
                print_str("FW Updates affect only this unit.\n");
                break;
            case MLU_AFFECTS_MULTIPLE_LU:
                print_str("FW Updates affect multiple logical units.\n");
                break;
            case MLU_AFFECTS_ALL_LU:
                print_str("FW Updates affect all logical units.\n");
                break;
            }*/
            if (current.firmwareSlotInfo.firmwareSlotInfoValid)
            {
                print_str("Firmware Slot Info:\n");
                for (uint8_t counter = UINT8_C(0); counter < current.firmwareSlotInfo.numberOfSlots; ++counter)
                {
// slot number, read only?, active slot?, next active slot?, firmware revision in that slot
#define FIRMWARE_SLOT_STRING_REVISION_LENGTH 14
                    DECLARE_ZERO_INIT_ARRAY(char, slotRevision, FIRMWARE_SLOT_STRING_REVISION_LENGTH);
                    printf("\tSlot %" PRIu8, counter + 1);
                    if ((counter + 1) == 1 && current.firmwareSlotInfo.slot1ReadOnly)
                    {
                        print_str(" (Read Only)");
                    }
                    if ((counter + 1) == current.firmwareSlotInfo.activeSlot)
                    {
                        print_str(" (Active)");
                    }
                    if (current.firmwareSlotInfo.nextSlotToBeActivated != 0 &&
                        (counter + 1) == current.firmwareSlotInfo.nextSlotToBeActivated)
                    {
                        print_str(" (Next Active)");
                    }
                    if (safe_strlen(current.firmwareSlotInfo.slotRevisionInfo[counter].revision))
                    {
                        if (0 != safe_strcpy(slotRevision, FIRMWARE_SLOT_STRING_REVISION_LENGTH,
                                             current.firmwareSlotInfo.slotRevisionInfo[counter].revision))
                            M_UNLIKELY
                            {
                                perror("Error copying firmware slot revision string");
                            }
                    }
                    else
                    {
                        if (0 != safe_strcpy(slotRevision, FIRMWARE_SLOT_STRING_REVISION_LENGTH, "Not Available"))
                            M_UNLIKELY
                            {
                                perror("Error copying firmware slot revision string");
                            }
                    }
                    printf(": %s\n", slotRevision);
                }
            }
        }
        if (current.additionalMicrocodeStatus)
        {
            print_str("Additional Microcode Status: Supported\n");
            if (current.microcodeStatusValid)
            {
                printf("Microcode Status Buffer ID: %" PRIu8 "\n", current.microcodeStatusBufferID);
                printf("Activated Microcode Status: 0x%02X (%s)\n",
                       C_CAST(unsigned int, current.activatedMicrocodeStatus),
                       fwdl_Activated_Microcode_Status_Description(current.activatedMicrocodeStatus));
                printf("Redundant Microcode Status: 0x%02X (%s)\n",
                       C_CAST(unsigned int, current.redundantMicrocodeStatus),
                       fwdl_Redundant_Microcode_Status_Description(current.redundantMicrocodeStatus));
                printf("Download Microcode Status: 0x%02X (%s)\n",
                       C_CAST(unsigned int, current.downloadMicrocodeStatus),
                       fwdl_Download_Microcode_Status_Description(current.downloadMicrocodeStatus));
                printf("Maximum Microcode Image Size (Bytes): %" PRIu32 "%s\n",
                       current.downloadMicrocodeMaximumSize,
                       current.downloadMicrocodeMaximumSize == 0 ? " (no usable maximum reported)" : "");
                printf("Expected Buffer Offset: 0x%08" PRIX32 "%s\n",
                       current.downloadMicrocodeExpectedBufferOffset,
                       current.downloadMicrocodeExpectedBufferOffset == UINT32_MAX ? " (arbitrary offsets accepted)" : "");
            }
            else
            {
                print_str("Microcode Status: Unavailable\n");
            }
        }
        if (current.scsiInfoPossiblyIncomplete)
        {
            print_str("\nWARNING: FWDL Support information may be incomplete.\n");
            print_str("This can happen on old SCSI drives that don't allow\n");
            print_str("write buffer \"service actions\" to be reported in the\n");
            print_str("\"report supported op codes\" command.\n");
            print_str("Refer to the product documentation for support information.\n\n");
        }
        print_str("\n");
    }
}

enum {
    FIRMWARE_UPDATE_SEGMENT_SIZE_WIN_XP_COMPAT = UINT32_C(512)
};

static uint32_t fwdl_Pick_Compliant_Segment_Size(uint32_t cap,
                                                uint32_t microcodelength,
                                                const fwdlSupportedModes fwdlSupport);

#if defined(_WIN32)
static bool fwdl_Least_Common_Multiple(uint32_t first, uint32_t second, uint32_t* M_NONNULL result)
{
    if (first == 0 || second == 0)
    {
        return false;
    }
    uint32_t gcd = first;
    uint32_t divisor = second;
    while (divisor != 0)
    {
        const uint32_t remainder = gcd % divisor;
        gcd = divisor;
        divisor = remainder;
    }
    if (first / gcd > UINT32_MAX / second)
    {
        return false;
    }
    *result = (first / gcd) * second;
    return true;
}
#endif

static uint32_t get_fwdl_segment_size_from_os_limits(const tDevice* M_NONNULL device,
                                                     const uint32_t           currentUpdateLen,
                                                     const fwdlSupportedModes fwdlSupport,
                                                     const uint32_t           microcodelength)
{
    uint32_t updateLen = currentUpdateLen;
    if (currentUpdateLen == 0)
    {
        return updateLen; // If the current update length is 0, return 0 as no valid segment size can be determined.
    }
    // Now, in Windows make further adjustments to work with Windows properly.
#if defined(_WIN32)
    // device minimum transfer size, in bytes
    const uint32_t fwdlMinBytes = fwdlSupport.minSegmentSizeBytes;
    if (device->os_info.fwdlIOsupport.fwdlIOSupported)
    {
        const uint32_t alignment = device->os_info.fwdlIOsupport.payloadAlignment;
        const uint32_t maxTransfer = device->os_info.fwdlIOsupport.maxXferSize;
        if (alignment != 0 && maxTransfer != 0 && microcodelength % alignment == 0)
        {
            const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
            const uint32_t commandAlignment = get_Device_DriveType(device) == ATA_DRIVE ? LEGACY_DRIVE_SEC_SIZE
                                            : get_Device_DriveType(device) == NVME_DRIVE ? UINT32_C(4)
                                                                                         : UINT32_C(1);
            uint32_t apiBoundary = 0;
            if (fwdl_Least_Common_Multiple(boundary, alignment, &apiBoundary) &&
                fwdl_Least_Common_Multiple(apiBoundary, commandAlignment, &apiBoundary))
            {
                fwdlSupportedModes apiSupport = fwdlSupport;
                apiSupport.driveOffsetBoundaryInBytes = apiBoundary;
                const uint32_t apiSize = fwdl_Pick_Compliant_Segment_Size(
                    M_Min(currentUpdateLen, maxTransfer), microcodelength, apiSupport);
                if (apiSize != 0)
                {
                    return apiSize;
                }
            }
        }
        // ATA and SCSI can fall back to passthrough; NVMe has no equivalent fallback here.
        return get_Device_DriveType(device) == NVME_DRIVE ? UINT32_C(0) : currentUpdateLen;
    }
    else if (!device->os_info.fwdlIOsupport.fwdlIOSupported &&
             device->os_info.ioType == WIN_IOCTL_ATA_PASSTHROUGH)
    {
        // changing the transfer size to single blocks as a workaround for old drivers. This is more
        // generic than I would like, but do not currently have a better solution for this old issue.
        // This issue goes back to Windows XP ATA passthrough days and only single sector transfers work
        // properly on these old, strange drivers. Ideally this check is more enhanced for specific
        // drivers that are known to have this issue, but there is not currently enough information to
        // setup this more complicated check. -TJE
        // equivalent of "minimum <= 1 sector" in both unit systems (legacy: 512B blocks, V3: bytes)
        if (fwdlMinBytes <= UINT32_C(512))
        {
            updateLen = FIRMWARE_UPDATE_SEGMENT_SIZE_WIN_XP_COMPAT;
        }
        else
        {
            // AKA it will definitely NOT work
            updateLen = 0;
        }
    }
#else
    M_USE_UNUSED(device);
    M_USE_UNUSED(fwdlSupport);
    M_USE_UNUSED(microcodelength);
#endif
    return updateLen;
}

//! \fn uint32_t fwdl_Round_Segment_Size_To_Boundary(const tDevice* device, const uint32_t candidate, const fwdlSupportedModes fwdlSupport)
//! \brief Rounds a segment size candidate down to the drive's boundary requirement while keeping
//!        it valid against the device's minimum segment size.
//! \return 0 if no valid alignment exists for the candidate.
static uint32_t fwdl_Round_Segment_Size_To_Boundary(const tDevice* M_NONNULL      device,
                                                    const uint32_t                 candidate,
                                                    const fwdlSupportedModes         fwdlSupport)
{
    M_USE_UNUSED(device);
    const uint32_t minBytes = fwdlSupport.minSegmentSizeBytes;
    const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
    const uint32_t alignedTo = candidate - (candidate % boundary);
    if (alignedTo > 0 && alignedTo >= minBytes)
    {
        return alignedTo;
    }
    return 0;
}

//! \fn uint32_t fwdl_Pick_Compliant_Segment_Size(uint32_t cap, uint32_t microcodelength, const fwdlSupportedModes fwdlSupport)
//! \brief Selects the largest boundary-aligned segment size at or below cap with which
//!        microcodelength can be written such that every segment - including the partial final
//!        segment, which is issued as its own download command - meets the device minimum segment
//!        size.
//! \return The compliant size, or 0 if no compliant size exists at or below cap.
static uint32_t fwdl_Pick_Compliant_Segment_Size(uint32_t             cap,
                                                 uint32_t             microcodelength,
                                                 const fwdlSupportedModes fwdlSupport)
{
    const uint32_t minBytes = fwdlSupport.minSegmentSizeBytes;
    const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
    uint32_t candidate  = cap - (cap % boundary);
    while (candidate > 0 && candidate >= minBytes)
    {
        const uint32_t remainder = microcodelength % candidate;
        if (remainder == 0 || remainder >= minBytes)
        {
            return candidate;
        }
        if (candidate < boundary)
        {
            break;
        }
        candidate -= boundary;
    }
    return 0;
}

static uint32_t get_fwdl_segment_size_from_dev_limits(const tDevice* M_NONNULL    device,
                                                      const fwdlSupportedModes    fwdlSupport,
                                                      uint32_t                    microcodelength)
{
    // limits are byte-valued: min in bytes (0 = none), max in bytes (UINT32_MAX = none)
    uint32_t devXferSizeBytes = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE);
    if (devXferSizeBytes == 0)
    {
        return 0;
    }
    const uint32_t minBytes = fwdlSupport.minSegmentSizeBytes;
    const uint32_t maxBytes = fwdlSupport.maxSegmentSizeBytes;
    uint32_t     updateLen  = 0;
    const uint32_t cap = maxBytes == UINT32_MAX ? devXferSizeBytes : M_Min(maxBytes, devXferSizeBytes);
    if (get_Device_DriveType(device) == SCSI_DRIVE && microcodelength > 0 &&
        microcodelength <= cap && microcodelength >= minBytes &&
        microcodelength < M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1)))
    {
        // A single command starts at offset zero, regardless of the offset boundary.
        return cap;
    }
    if (minBytes == 0 && maxBytes == UINT32_MAX)
    {
        // No minimum or maximum required by the device, so make sure this will simply "just work"
        updateLen = devXferSizeBytes;
        if (microcodelength > 0)
        {
            // find a length that divides the microcodelength more evenly when easy to adjust
            if (microcodelength % updateLen == 0)
            {
                // no adjustment needed, but fall through to the boundary alignment check below
            }
            else
            {
                if (microcodelength < updateLen)
                {
                    updateLen = microcodelength;
                }
                else
                {
                    uint32_t segmentCount = microcodelength / updateLen;
                    uint32_t adjusted     = microcodelength / segmentCount;
                    if (adjusted <= updateLen)
                    {
                        updateLen = adjusted; // only ever shrinks
                    }
                }
            }
        }
    }
    else
    {
        // First evaluate min/max requirements (if they exist)
        if (minBytes > devXferSizeBytes)
        {
            // the minimum requirement is greater than what is possible. This is not supportable on this
            // OS/device combo. So return a 0 to indicate this issue.
            return 0;
        }
        updateLen = (maxBytes == UINT32_MAX) ? devXferSizeBytes : M_Min(maxBytes, devXferSizeBytes);
        if (microcodelength > 0)
        {
            // pick a size such that both full segments and the partial final segment meet the device min/max
            updateLen = fwdl_Pick_Compliant_Segment_Size(updateLen, microcodelength, fwdlSupport);
        }
    }
    // round DOWN to the device's boundary requirement
    if (updateLen > 0)
    {
        updateLen = fwdl_Round_Segment_Size_To_Boundary(device, updateLen, fwdlSupport);
    }
    return updateLen;
}

static uint32_t get_fwdl_segment_size_from_ata_passthrough_limits(const tDevice* M_NONNULL device,
                                                                   uint32_t updateLen)
{
    if (get_Device_DriveType(device) == ATA_DRIVE && get_Device_InterfaceType(device) != IDE_INTERFACE &&
        !get_Hack_ATA_Always_Use_TPSIU_For_SAT_Passthrough(device))
    {
        // Without TPSIU, SAT can obtain the block count only from the 8-bit sector count register.
        updateLen = M_Min(updateLen, UINT32_C(0xFF) * UINT32_C(512));
    }
    return updateLen;
}

static uint32_t fwdl_Get_Segment_Size_For_Microcode_ByValue(const tDevice* M_NONNULL device,
                                                            uint32_t                 requestedSize,
                                                            fwdlSupportedModes       fwdlSupport,
                                                            uint32_t                 microcodelength)
{
    uint32_t updateLen = requestedSize;
    // Always allow overriding this automatic mode with the user's requested size!
    if (requestedSize == FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO)
    {
        if (get_Device_DriveType(device) == NVME_DRIVE)
        {
            // Ensure all segments meet NVMe granularity requirements. Combine the device boundary
            // and the 4-byte command unit using their least common multiple (boundary / GCD * 4).
            // A known image length must also be a multiple so the final segment meets the boundary.
            const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
            const uint32_t divisor = boundary % UINT32_C(4) == 0 ? UINT32_C(4)
                                     : boundary % UINT32_C(2) == 0 ? UINT32_C(2) : UINT32_C(1);
            if (boundary / divisor > UINT32_MAX / UINT32_C(4))
            {
                return 0;
            }
            fwdlSupport.driveOffsetBoundaryInBytes = (boundary / divisor) * UINT32_C(4);
            if (microcodelength % fwdlSupport.driveOffsetBoundaryInBytes != 0)
            {
                return 0;
            }
        }
        updateLen = get_fwdl_segment_size_from_dev_limits(device, fwdlSupport, microcodelength);
        updateLen = get_fwdl_segment_size_from_ata_passthrough_limits(device, updateLen);
        updateLen = get_fwdl_segment_size_from_os_limits(device, updateLen, fwdlSupport, microcodelength);
        // OS or passthrough limits can shrink the size or leave it not a multiple of
        // the drive's offset boundary. When the size is below the
        // device minimum, leaves the final partial segment under the minimum, or violates the
        // boundary, re-derive a compliant size at or below the allowed cap. With an unknown
        // microcode length (0) the remainder check is a no-op and only the boundary and minimum
        // compliance apply. A 0 result aborts the download with TRANSFER_SIZE_UNAVAILABLE.
        if (updateLen > 0)
        {
            const uint32_t minBytes = fwdlSupport.minSegmentSizeBytes;
            const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
            const uint32_t remainder = microcodelength % updateLen;
            const bool singleScsiTransfer = get_Device_DriveType(device) == SCSI_DRIVE &&
                                            microcodelength > 0 && microcodelength <= updateLen &&
                                            microcodelength >= minBytes;
            if (!singleScsiTransfer &&
                (updateLen < minBytes || (remainder != 0 && remainder < minBytes) || updateLen % boundary != 0))
            {
                updateLen = fwdl_Pick_Compliant_Segment_Size(updateLen, microcodelength, fwdlSupport);
            }
        }
    }
    return microcodelength == 0 ? updateLen : M_Min(updateLen, microcodelength);
}

//! \brief Calculates the appropriate transfer size for segmented and deferred download modes.
//! \deprecated Legacy ABI: \a fwdlSupport is passed by value and the parameter is frozen at the
//! version 2 layout so already-compiled callers keep a compatible argument size. The frozen
//! layout is translated into the current layout before sizing, so results match the pointer-based
//! replacement. Use get_fwdl_segment_size_for_microcode_V2() instead.
M_DEPRECATED_REASON("Legacy ABI: fwdlSupport is passed by value in the frozen version 2 layout; use get_fwdl_segment_size_for_microcode_V2() instead.")
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API uint32_t get_fwdl_segment_size_for_microcode(const tDevice* M_NONNULL device,
                                                      uint32_t                 requestedSize,
                                                      supportedDLModes         fwdlSupport,
                                                      uint32_t                 microcodelength)
{
    // the frozen version 2 layout is translated into the current layout, then the normal
    // sizing code runs against it
    fwdlSupportedModes current;
    if (fwdlSupport.version < SUPPORTED_FWDL_MODES_VERSION_V1 ||
        fwdlSupport.version > SUPPORTED_FWDL_MODES_VERSION_V2 ||
        !fwdl_Import_To_Current(device, &current, &fwdlSupport, sizeof(supportedDLModes)))
    {
        return 0;
    }
    return get_fwdl_segment_size_for_microcode_V2(device, requestedSize, &current, microcodelength);
}

M_PARAM_RO(1)
M_PARAM_RO(3)
OPENSEA_OPERATIONS_API uint32_t get_fwdl_segment_size_for_microcode_V2(const tDevice* M_NONNULL device,
                                                      uint32_t                 requestedSize,
                                                      const ptrFwdlSupportedModes M_NONNULL fwdlSupport,
                                                      uint32_t                 microcodelength)
{
    if (fwdlSupport == M_NULLPTR || fwdlSupport->size < sizeof(supportedDLModesV1) ||
        fwdlSupport->version < SUPPORTED_FWDL_MODES_VERSION_V1)
    {
        return 0;
    }
    // The full copy only runs once the current layout size and version match, so a
    // legacy-sized caller's structure is never read past its bounds.
    fwdlSupportedModes current;
    M_INITIALIZE_STRUCTURE(&current, sizeof(current));
    if (fwdlSupport->size >= sizeof(fwdlSupportedModes) &&
        fwdlSupport->version >= FWDL_MODES_SUPPORTED_VERSION)
    {
        current = *fwdlSupport;
    }
    else if (!fwdl_Import_To_Current(device, &current, fwdlSupport, fwdlSupport->size))
    {
        return 0;
    }
    return fwdl_Get_Segment_Size_For_Microcode_ByValue(device, requestedSize, current, microcodelength);
}

static uint16_t fwdl_Bytes_To_Legacy_Blocks(uint32_t bytes)
{
    return bytes % UINT32_C(512) == 0 && bytes / UINT32_C(512) <= UINT16_MAX
               ? M_STATIC_CAST(uint16_t, bytes / UINT32_C(512))
               : UINT16_C(0);
}

//! \brief This function takes a device handle, requestedSize, and fwdlSupport, and finds the
//! firmware download segment size that should work best with the given input values on this
//! specific device.
//! \deprecated Legacy ABI: \a fwdlSupport is passed by value and the parameter is frozen at the
//! version 2 layout so already-compiled callers keep a compatible argument size. Use
//! get_fwdl_segment_size_V2() instead.
M_DEPRECATED_REASON("Legacy ABI: fwdlSupport is passed by value in the frozen version 2 layout; use get_fwdl_segment_size_V2() instead.")
M_PARAM_RO(1)
OPENSEA_OPERATIONS_API uint16_t get_fwdl_segment_size(const tDevice* M_NONNULL device,
                                                      uint16_t                 requestedSize,
                                                      supportedDLModes         fwdlSupport)
{
    // the frozen version 2 layout is translated into the current layout first
    fwdlSupportedModes current;
    if (fwdlSupport.version < SUPPORTED_FWDL_MODES_VERSION_V1 ||
        fwdlSupport.version > SUPPORTED_FWDL_MODES_VERSION_V2 ||
        !fwdl_Import_To_Current(device, &current, &fwdlSupport, sizeof(supportedDLModes)))
    {
        return 0;
    }
    // call the current API directly to avoid self-deprecation warnings in this translation unit
    const uint32_t bytes = get_fwdl_segment_size_for_microcode_V2(
        device, M_STATIC_CAST(uint32_t, requestedSize) * UINT32_C(512), &current, 0);
    return fwdl_Bytes_To_Legacy_Blocks(bytes);
}

M_PARAM_RO(1)
M_PARAM_RO(3)
OPENSEA_OPERATIONS_API uint16_t get_fwdl_segment_size_V2(const tDevice* M_NONNULL device,
                                                          uint16_t                 requestedSize,
                                                          const ptrFwdlSupportedModes M_NONNULL fwdlSupport)
{
    const uint32_t bytes = get_fwdl_segment_size_for_microcode_V2(
        device, M_STATIC_CAST(uint32_t, requestedSize) * UINT32_C(512), fwdlSupport, 0);
    return fwdl_Bytes_To_Legacy_Blocks(bytes);
}
