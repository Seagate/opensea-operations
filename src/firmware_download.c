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

// V4 write-safety predicate: an older-version caller may pass a structure smaller than the current
// one, so the byte-valued field may only be written when the caller's struct is at least V4 sized.
static M_INLINE bool fwdl_opts_is_V4(const firmwareUpdateData* M_NONNULL options)
{
    return options->size >= sizeof(firmwareUpdateDataV4);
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
            // line segment size overrides) set it directly. Both 0 = auto-select. The legacy field is kept as
            // the 512B-block floor: the download math below still operates on it.
            const uint32_t effectiveBytes = (options->segmentSizeBytes != 0)
                                               ? options->segmentSizeBytes
                                               : (C_CAST(uint32_t, options->segmentSize)
                                                  * C_CAST(uint32_t, LEGACY_DRIVE_SEC_SIZE));
            options->segmentSizeBytes = effectiveBytes;
            options->segmentSize      = M_STATIC_CAST(
                uint16_t, M_Min(C_CAST(uint32_t, effectiveBytes / LEGACY_DRIVE_SEC_SIZE), UINT32_C(0xFFFF)));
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

        bool             automaticModeDetection = false;
        supportedDLModes fwdlSupport;
        M_INITIALIZE_STRUCTURE(&fwdlSupport, sizeof(supportedDLModes));
        fwdlSupport.version = SUPPORTED_FWDL_MODES_VERSION;
        fwdlSupport.size    = sizeof(supportedDLModes);
        get_Supported_FWDL_Modes(device, &fwdlSupport);

        if (options->dlMode == FWDL_UPDATE_MODE_AUTOMATIC)
        {
            automaticModeDetection = true;
            options->dlMode        = fwdlSupport.recommendedDownloadMode;
            // special case. Some SAS controllers (PMC 8070) filter the SCSI write buffer command mode and will not
            // allow deferred download So change this to segmented for this case.
            if (device->drive_info.passThroughHacks.scsiHacks.writeBufferNoDeferredDownload)
            {
                options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
            }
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
            os_Lock_Device(device);
            ret                     = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                                options->firmwareSlot, options->existingFirmwareImage, false, false, 60,
                                                                nvmeForceCA, nvmeForceCommitAction,
                                                                nvmeforceDisableReset); // giving 60 seconds to activate the firmware
            options->activateFWTime = options->avgSegmentDlTime = get_tDevice_Last_Command_Completion_Time_NS(device);
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
            if (get_Device_DriveType(device) != NVME_DRIVE && ret == OS_PASSTHROUGH_FAILURE &&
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
                ret = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                options->firmwareSlot, options->existingFirmwareImage, false, false, 60,
                                                nvmeForceCA, nvmeForceCommitAction, nvmeforceDisableReset);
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
        if (options->dlMode == FWDL_UPDATE_MODE_FULL || options->dlMode == FWDL_UPDATE_MODE_TEMP)
        {
            eDownloadMode mode = DL_FW_FULL;
            if (options->dlMode == FWDL_UPDATE_MODE_TEMP)
            {
                mode = DL_FW_TEMP;
            }
            os_Lock_Device(device);
            // single command to do the whole download
            ret = firmware_Download_Command(device, mode, 0, options->firmwareMemoryLength, options->firmwareFileMem,
                                            options->bufferID, false, true, true, 60, nvmeForceCA,
                                            nvmeForceCommitAction, nvmeforceDisableReset);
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

            if (get_Device_DriveType(device) == NVME_DRIVE && options->dlMode == FWDL_UPDATE_MODE_SEGMENTED)
            {
                options->dlMode = FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE;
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
            case FWDL_UPDATE_MODE_DEFERRED:
                downloadMode = DL_FW_DEFERRED;
                if (device->drive_info.passThroughHacks.scsiHacks.writeBufferNoDeferredDownload)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str(
                            "\nWARNING: This controller is known to filter the SCSI write-buffer command and block "
                            "deferred download.\n");
                        print_str("         If the firmware update fails, try using segmented download instead.\n\n");
                    }
                }
                break;
            case FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE:
                downloadMode = DL_FW_DEFERRED_SELECT_ACTIVATE;
                if (device->drive_info.passThroughHacks.scsiHacks.writeBufferNoDeferredDownload)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        print_str(
                            "\nWARNING: This controller is known to filter the SCSI write-buffer command and block "
                            "deferred download.\n");
                        print_str("         If the firmware update fails, try using segmented download instead.\n\n");
                    }
                }
                break;
            }

            options->segmentSize = M_STATIC_CAST(
                uint16_t,
                get_fwdl_segment_size_for_microcode(
                    device, M_STATIC_CAST(uint32_t, options->segmentSize) * LEGACY_DRIVE_SEC_SIZE,
                    fwdlSupport, options->firmwareMemoryLength) / LEGACY_DRIVE_SEC_SIZE);
            if (fwdl_opts_is_V4(options))
            {
                // the byte-valued field mirrors the actual segment size used (0 = nothing was selected)
                options->segmentSizeBytes = M_STATIC_CAST(uint32_t, options->segmentSize) * LEGACY_DRIVE_SEC_SIZE;
            }

            if (options->segmentSize == 0)
            {
                // no size met both the device and OS requirements on this hardware, so do not
                // attempt the download at all. The caller can suggest a user override of the
                // segment size if one is possible.
                ret = TRANSFER_SIZE_UNAVAILABLE;
                return ret;
            }

            downloadSize      = options->segmentSize * LEGACY_DRIVE_SEC_SIZE;
            downloadBlocks    = options->firmwareMemoryLength / downloadSize;
            downloadRemainder = options->firmwareMemoryLength % downloadSize;

#if defined(_WIN32) && defined(WINVER)
#    if WINVER >= SEA_WIN32_WINNT_WIN10
            // saving this for later since we may need to turn it off...
            bool deviceSupportsWinAPI = device->os_info.fwdlIOsupport.fwdlIOSupported;
            if (get_Device_DriveType(device) != NVME_DRIVE && deviceSupportsWinAPI && downloadMode == DL_FW_DEFERRED)
            {
                // check if alignment requirements will be met
                if (options->firmwareMemoryLength % device->os_info.fwdlIOsupport.payloadAlignment ||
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
            os_Lock_Device(device);
            // start the download
            currentDownloadBlock = 0;
            while (currentDownloadBlock < downloadBlocks)
            {
                bool     lastSegment  = false;
                bool     firstSegment = false;
                uint32_t fwdlTimeout  = UINT32_C(30);
                if (currentDownloadBlock + 1 == downloadBlocks && downloadRemainder == 0)
                {
                    lastSegment = true;
                    fwdlTimeout = 60;
                }
                else if (currentDownloadBlock == 0)
                {
                    firstSegment = true;
                }
                ret = firmware_Download_Command(device, downloadMode, downloadOffset, downloadSize,
                                                &options->firmwareFileMem[downloadOffset], options->bufferID, false,
                                                firstSegment, lastSegment, fwdlTimeout, nvmeForceCA,
                                                nvmeForceCommitAction, nvmeforceDisableReset);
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
                    if (automaticModeDetection &&
                        (downloadMode == DL_FW_DEFERRED || downloadMode == DL_FW_DEFERRED_SELECT_ACTIVATE) &&
                        downloadOffset == 0 && get_Device_DriveType(device) != NVME_DRIVE)
                    {
                        // possible drive bug where it reported an unsupported mode
                        // try changing to a segmented mode
                        // This retry is only when not forcing a specific mode and when the very first segment fails.
                        // 2 more conditions for this.
                        //  1. For SCSI/SAS, need to look for invalid field in CDB. An invalid firmware returns invalid
                        //  field in parameter list, so if you get invalid field in parameter, do NOT retry.
                        //  2. For ATA/SATA, need to look for a command abort in the rtfrs. There is no other way for
                        //  SATA to specify things, so it is a less robust check
                        if (get_Device_DriveType(device) == ATA_DRIVE &&
                            device->drive_info.lastCommandRTFRs.status & ATA_STATUS_BIT_ERROR &&
                            device->drive_info.lastCommandRTFRs.error & ATA_ERROR_BIT_ABORT)
                        {
                            options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
                            downloadMode    = DL_FW_SEGMENTED;
                            if (device->deviceVerbosity > VERBOSITY_QUIET)
                            {
                                print_str(
                                    "\nAutomatic deferred download failed. Either the drive does not support this "
                                    "mode\n");
                                print_str("or this is an invalid firmware image for this device.\n");
                                print_str("Retrying the download with segmented download mode to verify.\n");
                                flush_stdout();
                            }
                            continue;
                        }
                        else if (get_Device_DriveType(device) == SCSI_DRIVE)
                        {
                            if (is_Invalid_Field_In_CDB(device->drive_info.lastCommandSenseData, SPC3_SENSE_LEN))
                            {
                                options->dlMode = FWDL_UPDATE_MODE_SEGMENTED;
                                downloadMode    = DL_FW_SEGMENTED;
                                if (device->deviceVerbosity > VERBOSITY_QUIET)
                                {
                                    print_str("\nAutomatic deferred download failed. Either the drive does not support "
                                              "this mode\n");
                                    print_str("or this is an invalid firmware image for this device.\n");
                                    print_str("Retrying the download with segmented download mode to verify.\n");
                                    flush_stdout();
                                }
                                continue;
                            }
                            else
                            {
                                // this is not a case to issue a retry as it looks like the drive rejected the command
                                // for another reason
                                break;
                            }
                        }
                        else
                        {
                            // this is not a case to issue a retry as it looks like the drive rejected the command for
                            // another reason
                            break;
                        }
                    }
                    else
                    {
                        // error occurred for a specific mode rather than automatic mode for deferred download, so exit
                        // and do not continue trying the download.
                        break;
                    }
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
                    // this means that we had an error on the last sector, which is a drive bug in old products.
                    // Check that we don't have RTFRs from the last command and that the sense data does not say
                    // "unaligned write command" We may need to expand this check if we encounter this problem in other
                    // OS's or on other kinds of controllers (currently this is from a motherboard)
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
                if (get_Device_DriveType(device) == ATA_DRIVE)
                {
                    // round the remainder to the nearest sector since ATA talks in terms of sectors
                    downloadRemainder = ((downloadRemainder + LEGACY_DRIVE_SEC_SIZE) - 1) / LEGACY_DRIVE_SEC_SIZE;
                    // convert number of sectors back to bytes
                    downloadRemainder *= LEGACY_DRIVE_SEC_SIZE;
                }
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
                        ret = firmware_Download_Command(device, downloadMode, downloadOffset, downloadRemainder,
                                                        &options->firmwareFileMem[downloadOffset], options->bufferID,
                                                        false, false, true, 60, nvmeForceCA, nvmeForceCommitAction,
                                                        nvmeforceDisableReset);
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
                    ret = firmware_Download_Command(device, downloadMode, downloadOffset, downloadRemainder,
                                                    &options->firmwareFileMem[downloadOffset], options->bufferID, false,
                                                    false, true, 60, nvmeForceCA, nvmeForceCommitAction,
                                                    nvmeforceDisableReset);
                }
#    else
                // not windows 10 API, so just issue the command
                ret = firmware_Download_Command(device, downloadMode, downloadOffset, downloadRemainder,
                                                &options->firmwareFileMem[downloadOffset], options->bufferID, false,
                                                false, true, 60, nvmeForceCA, nvmeForceCommitAction,
                                                nvmeforceDisableReset);
#    endif
#else
                // not windows 10 API, so just issue the command
                ret = firmware_Download_Command(device, downloadMode, downloadOffset, downloadRemainder,
                                                &options->firmwareFileMem[downloadOffset], options->bufferID, false,
                                                false, true, 60, nvmeForceCA, nvmeForceCommitAction,
                                                nvmeforceDisableReset);
#endif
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
                        // this means that we had an error on the last sector, which is a drive bug in old products.
                        // Check that we don't have RTFRs from the last command and that the sense data does not say
                        // "unaligned write command" We may need to expand this check if we encounter this problem in
                        // other OS's or on other kinds of controllers (currently this is from a motherboard)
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
                ret = firmware_Download_Command(device, DL_FW_ACTIVATE, 0, 0, options->firmwareFileMem,
                                                options->firmwareSlot, false, false, false, 60, nvmeForceCA,
                                                nvmeForceCommitAction, nvmeforceDisableReset);
                options->activateFWTime = options->avgSegmentDlTime =
                    get_tDevice_Last_Command_Completion_Time_NS(device);
                ret = check_For_Power_Cycle_Required(ret, device);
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
//! \note Do not use directly. The current public structure (V3) is defined in
//! firmware_download.h.
typedef struct s_supportedDLModesV1
{
    size_t   size; //!< set to sizeof(supportedDLModes)
    uint32_t version; //!< set to SUPPORTED_FWDL_MODES_VERSION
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

//! \brief Structure representing the supported download modes by a device, as of version 2.
//! \details This internal copy exists only so the size and version of a caller-supplied
//! structure can be validated on any CPU. Same field layout as V1.
//! \since V2 The \a recommendedDownloadMode field changed from the legacy eDownloadMode
//!            enum to eFirmwareUpdateMode (same values; no translation required).
//! \note Do not use directly. The current public structure (V3) is defined in
//! firmware_download.h.
typedef struct s_supportedDLModesV2
{
    size_t   size; //!< set to sizeof(supportedDLModes)
    uint32_t version; //!< set to SUPPORTED_FWDL_MODES_VERSION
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
    eFirmwareUpdateMode recommendedDownloadMode; //!< The recommended firmware update mode for
                                                  //!< this device and the OS currently in use.
                                                  //!< \since V2 (V1 used eDownloadMode)
    SCSIMicrocodeActivation codeActivation; //!< SAS Only field that describes how it handles
                                             //!< the activation of new microcode on FULL and
                                             //!< Segmented modes.
    eMLU multipleLogicalUnitsAffected; //!< Only set for multi-lun devices (SAS). NVMe also
                                       //!< sets this since firmware updates affect all
                                       //!< namespaces on the controller.
    firmwareSlotInfo firmwareSlotInfo; //!< NVMe firmware slot info. May be unused on SAS/SATA
                                       //!< or populate only a couple fields since these
                                       //!< interfaces do not support multiple firmware slots.
} supportedDLModesV2, *ptrSupportedDLModesV2;

#define SUPPORTED_FWDL_MODES_VERSION_V3 3

//! \brief Structure representing the supported download modes by a device, as of version 3
//! (current).
//! \details This internal copy exists only so the size of a caller-supplied structure can be
//! validated on any CPU. It must mirror the public supportedDLModes in firmware_download.h
//! field for field. Do not change one without the other.
//! \since V3 Added \a writeBuffer16Supported and the byte-valued segment limit/transfer size
//!            fields. The block-unit fields above remain for backwards compatibility only.
//! \note Do not use directly. Use the public supportedDLModes from firmware_download.h.
typedef struct s_supportedDLModesV3
{
    size_t   size; //!< set to sizeof(supportedDLModes)
    uint32_t version; //!< set to SUPPORTED_FWDL_MODES_VERSION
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
    // The block-unit fields below are obsolete for V3+ consumers: they are populated for
    // backwards compatibility only, and their documented unit (512B blocks) was only ever
    // correct for ATA and NVMe.
    uint32_t minSegmentSize; //!< \deprecated Use minSegmentSizeBytes instead. 512B blocks.
                             //!< May not be accurate for SAS. 0 = no minimum.
    uint32_t maxSegmentSize; //!< \deprecated Use maxSegmentSizeBytes instead. 512B blocks.
                             //!< Raw byte values for SCSI. All F's = no maximum.
    uint16_t recommendedSegmentSize; //!< \deprecated Use recommendedTransferSizeBytes
                                     //!< instead. Recommended segment size in 512B blocks.
    uint8_t driveOffsetBoundary; //!< Drive offset boundary. This is 2^<value>.
    uint32_t driveOffsetBoundaryInBytes; //!< Drive offset boundary in bytes. This is the
                                         //!< bytes value from the power-of-2 calculation in
                                         //!< the comment above.
    eFirmwareUpdateMode recommendedDownloadMode; //!< The recommended firmware update mode for
                                                  //!< this device and the OS currently in use.
                                                  //!< \since V2 (V1 used eDownloadMode)
    SCSIMicrocodeActivation codeActivation; //!< SAS Only field that describes how it handles
                                             //!< the activation of new microcode on FULL and
                                             //!< Segmented modes.
    eMLU multipleLogicalUnitsAffected; //!< Only set for multi-lun devices (SAS). NVMe also
                                        //!< sets this since firmware updates affect all
                                        //!< namespaces on the controller.
    firmwareSlotInfo firmwareSlotInfo; //!< NVMe firmware slot info. May be unused on SAS/SATA
                                        //!< or populate only a couple fields since these
                                        //!< interfaces do not support multiple firmware slots.
    bool writeBuffer16Supported; //!< SCSI only. Specifies that the Write Buffer 16 command
                                 //!< (64-bit offsets) is supported for firmware updates. This
                                 //!< allows for much larger firmware images than the
                                 //!< 10-byte version of the command. \since V3
    // V3: byte-valued limits, authoritative for V3 and later. The legacy fields above vary
    // in unit by protocol (blocks for ATA/NVMe, raw bytes historically stored by the SCSI
    // paths), so the byte values below are the only reliable cross-protocol values.
    uint32_t minSegmentSizeBytes; //!< Minimum transfer size in bytes. 0 = no minimum. \since V3
    uint32_t maxSegmentSizeBytes; //!< Maximum transfer size in bytes. UINT32_MAX = no maximum.
                                  //!< \since V3
    uint32_t recommendedTransferSizeBytes; //!< Recommended transfer size in bytes. 0 = not
                                            //!< determinable. \since V3
} supportedDLModesV3, *ptrSupportedDLModesV3;

// V3/V4 write-safety predicates: older-version callers may pass a struct that is smaller than the
// current one, and discovery fills these structures in place, so any field added in a newer version
// must only be written when the caller's struct is at least as big as the version that introduced it.
static M_INLINE bool fwdl_modes_is_V3(const supportedDLModes* M_NONNULL modes)
{
    return modes->size >= sizeof(supportedDLModesV3);
}

typedef enum
{
    FWDL_LEGACY_SEGMENT_UNITS_BLOCKS = 0, // legacy field holds 512B blocks (ATA, NVMe)
    FWDL_LEGACY_SEGMENT_UNITS_BYTES  = 1  // legacy field holds raw bytes (SCSI discovery legacy behavior)
} eFwdlLegacySegmentUnits;

/*
	Keeps the block-unit legacy fields and the V3 byte-valued fields consistent: the legacy values are
	written exactly as they were always written (quirks included - SCSI paths store raw byte values in a
	field documented as \"512B blocks\"), while the V3 byte fields are the authoritative cross-protocol
	values with consistent sentinels (0 = no/unknown minimum, UINT32_MAX = no maximum).
*/
static void fwdl_Set_Segment_Size_Limit(ptrSupportedDLModes M_NONNULL supportedModes,
                                        eFwdlLegacySegmentUnits legacyUnits,
                                        bool                    isMax,
                                        uint32_t                legacyValue)
{
    if (isMax)
    {
        supportedModes->maxSegmentSize = legacyValue;
    }
    else
    {
        supportedModes->minSegmentSize = legacyValue;
    }
    if (!fwdl_modes_is_V3(supportedModes))
    {
        return;
    }
    uint32_t bytes;
    if (legacyUnits == FWDL_LEGACY_SEGMENT_UNITS_BLOCKS)
    {
        // 512B block value; the sentinel values are not block data, so they map straight through
        bytes = (legacyValue == UINT32_MAX) ? UINT32_MAX : legacyValue * UINT32_C(512);
    }
    else
    {
        bytes = legacyValue;
        // the report-all-ops path has historically stored 0xFFFF for \"size not reported\", which means
        // \"no maximum\" the same way UINT32_MAX does everywhere else
        if (isMax && legacyValue == UINT32_C(0xFFFF))
        {
            bytes = UINT32_MAX;
        }
    }
    if (isMax)
    {
        supportedModes->maxSegmentSizeBytes = bytes;
    }
    else
    {
        supportedModes->minSegmentSizeBytes = bytes;
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_ATA_Identify_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                  ptrSupportedDLModes M_NONNULL supportedModes)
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
        supportedModes->driveOffsetBoundaryInBytes          = LEGACY_DRIVE_SEC_SIZE;
        supportedModes->driveOffsetBoundary                 = 9;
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
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false,
                                    M_BytesTo2ByteValue(M_Byte1(device->drive_info.IdentifyData.ata.Word234),
                                                        M_Byte0(device->drive_info.IdentifyData.ata.Word234)));
    }
    else
    {
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false, UINT32_C(0));
    }
    if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word235)))
    {
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true,
                                    M_BytesTo2ByteValue(M_Byte1(device->drive_info.IdentifyData.ata.Word235),
                                                        M_Byte0(device->drive_info.IdentifyData.ata.Word235)));
    }
    else
    {
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true, UINT32_MAX);
    }
    if (is_Seagate_Family(device) == SEAGATE &&
        is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word243)) &&
        le16_to_host(device->drive_info.IdentifyData.ata.Word243) & BIT12)
    {
        supportedModes->seagateDeferredPowerCycleActivate     = true;
        supportedModes->deferredPowerCycleActivationSupported = true;
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_ATA_ID_Data_Log_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                     ptrSupportedDLModes M_NONNULL supportedModes)
{
    // now try reading the supportd capabilities page of the identify device data log for the remaining info
    // (deferred download)
    DECLARE_ZERO_INIT_ARRAY(uint8_t, supportedCapabilities, LEGACY_DRIVE_SEC_SIZE);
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
            }
            if (dlMicrocodeBits & BIT33)
            {
                supportedModes->fullBuffer = true;
            }
            if (dlMicrocodeBits & BIT32)
            {
                supportedModes->segmented = true;
            }
            fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true,
                                        M_BytesTo2ByteValue(M_Byte3(dlMicrocodeBits), M_Byte2(dlMicrocodeBits)));
            if (supportedModes->downloadMicrocodeSupported &&
                !(supportedModes->maxSegmentSize > 0 && supportedModes->maxSegmentSize < 0xFFFF))
            {
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true, UINT32_MAX);
            }
            fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false,
                                        M_BytesTo2ByteValue(M_Byte1(dlMicrocodeBits), M_Byte0(dlMicrocodeBits)));
            if (supportedModes->downloadMicrocodeSupported &&
                !(supportedModes->minSegmentSize > 0 && supportedModes->minSegmentSize < 0xFFFF))
            {
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false, UINT32_C(0));
            }
        }
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_ATA_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                  ptrSupportedDLModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    get_ATA_Identify_Supported_FWDL_Modes(device, supportedModes);
    get_ATA_ID_Data_Log_Supported_FWDL_Modes(device, supportedModes);
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues get_NVMe_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                   ptrSupportedDLModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    if (le16_to_host(device->drive_info.IdentifyData.nvme.ctrl.oacs) & BIT2)
    {
        supportedModes->downloadMicrocodeSupported = true;
        supportedModes->deferred                   = true;
        supportedModes->multipleLogicalUnitsAffected =
            MLU_AFFECTS_ALL_LU; // Firmware affects all namespaces attached to the controller
        // byte 260
        // BIT0 = firmware slot 1 is read only
        // BITS 3:1 = number of supported firmware slots
        // BIT4 = firmware activation without a reset
        // byte 319 - update granularity
        uint32_t updateGranularity                 = device->drive_info.IdentifyData.nvme.ctrl.fwug;
        supportedModes->driveOffsetBoundaryInBytes = updateGranularity * 4096;
        // NVMe reports transfer limits in bytes (via update granularity); no reported max
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false, UINT32_C(0));
        fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true, UINT32_MAX);
        if (updateGranularity == 0xFF)
        {
            // no granularity limits
            // 2^2 = 4, which is a dword and smallest unit for the NVMe command
            supportedModes->driveOffsetBoundary = 2;
            // 4 because of DWords
            supportedModes->driveOffsetBoundaryInBytes = 4;
        }
        else if (updateGranularity > 0)
        {
            supportedModes->driveOffsetBoundary =
                C_CAST(uint8_t, log2_power2(supportedModes->driveOffsetBoundaryInBytes));
            fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false,
                                        C_CAST(uint32_t, supportedModes->driveOffsetBoundaryInBytes /
                                                               LEGACY_DRIVE_SEC_SIZE));
            fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, true, UINT32_MAX);
        }
        else
        {
            // granularity not provided
            supportedModes->driveOffsetBoundary        = 2;
            supportedModes->driveOffsetBoundaryInBytes = 4;
            // 4096B assume this is the minimum
            fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false, UINT32_C(8));
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
            if (device->os_info.fwdlIOsupport.fwdlIOSupported)
            {
                // If we got here in Windows, then we need to make sure we follow any default rules MS sets for
                // using their API
                supportedModes->driveOffsetBoundaryInBytes = device->os_info.fwdlIOsupport.payloadAlignment;
                supportedModes->driveOffsetBoundary =
                    C_CAST(uint8_t, log2_power2(supportedModes->driveOffsetBoundaryInBytes));
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BLOCKS, false,
                                            supportedModes->driveOffsetBoundaryInBytes / LEGACY_DRIVE_SEC_SIZE);
            }
#endif // defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
        }
        // Vendor specific info lookup
        uint16_t id = M_BytesTo2ByteValue(device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 9],
                                          device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 8]);
        if (id == 0xFE19)
        {
            // maximum segment size reported in same format as granularity in VS byte 3082
            supportedModes->maxSegmentSize =
                (M_STATIC_CAST(uint32_t, device->drive_info.IdentifyData.nvme.ctrl.vs[VS_OFF_3072 + 10]) *
                 UINT32_C(4096)) /
                UINT32_C(512);
            // note division by 512 to match current use of this structure member
            if (fwdl_modes_is_V3(supportedModes))
            {
                supportedModes->maxSegmentSizeBytes = supportedModes->maxSegmentSize * UINT32_C(512);
            }
        }
#if defined(_WIN32) && WINVER >= SEA_WIN32_WINNT_WIN10
        if (device->os_info.fwdlIOsupport.fwdlIOSupported)
        {
            // If Windows, then we need to make sure we don't break their rules.-TJE
            if ((supportedModes->maxSegmentSize / 512) > device->os_info.fwdlIOsupport.maxXferSize)
            {
                supportedModes->maxSegmentSize =
                    device->os_info.fwdlIOsupport.maxXferSize / 512; // segments are in 512B blocks for
            }
            if (fwdl_modes_is_V3(supportedModes))
            {
                // preserve the UINT32_MAX "no maximum" sentinel instead of multiplying it
                supportedModes->maxSegmentSizeBytes = supportedModes->maxSegmentSize == UINT32_MAX
                                                         ? UINT32_MAX
                                                         : supportedModes->maxSegmentSize * UINT32_C(512);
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
                 slotIter <= supportedModes->firmwareSlotInfo.numberOfSlots &&
                 slotIter <= UINT32_C(7) /*max of 7 slots in spec and structure*/ && offset < UINT32_C(512);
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
static eReturnValues get_SCSI_Ext_Inq_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                           ptrSupportedDLModes M_NONNULL supportedModes)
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
                // bit 7 = dm_md_4 - temporary...not saving at this time since it's rarely used.
                // bit 6 = dm_md_5
                supportedModes->fullBuffer = M_ToBool(extendedInq[19] & BIT6);
                // bit 5 = dm_md_6 - segmented temporary...not saving at this time since it's rarely used
                // bit 4 = dm_md_7
                supportedModes->segmented = M_ToBool(extendedInq[19] & BIT4);
                // bit 3 = dm_md_d - deferred, select activation
                supportedModes->deferredSelectActivation = M_ToBool(extendedInq[19] & BIT3);
                // bit 2 = dm_md_e - deferred
                supportedModes->deferred = M_ToBool(extendedInq[19] & BIT2);
                // bit 1 = dm_md_f - activate deferred code (part of mode e. If mode e is supported, so should f
                // - TJE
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
static eReturnValues get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                                       ptrSupportedDLModes M_NONNULL supportedModes)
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
            if (reportAllOPsLength > SCSI_REPORT_ALL_OPS_MAX_LENGTH) // Check if reporting something invalid/wrong
            {
                ret = MEMORY_FAILURE;
                safe_free_aligned(&reportAllOPs);
                return ret;
            }
            reportAllOPsLength += REPORT_ALL_OPERATIONS_CODES_HEADER_LENGTH;
            safe_free_aligned(&reportAllOPs);
            reportAllOPs = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(reportAllOPsLength, sizeof(uint8_t),
                                                                            get_Device_IO_Minimum_Alignment(device)));
            if (reportAllOPs != M_NULLPTR)
            {
                if (SUCCESS == scsi_Report_Supported_Operation_Codes(device, false, REPORT_ALL, 0, 0,
                                                                     reportAllOPsLength, reportAllOPs))
                {
                    // loop through the data and check for the commands and service actions we
                    // are interested in.
                    uint32_t supportedCmdsIter   = UINT32_C(4);
                    uint16_t cmdDescriptorLength = UINT16_C(8);
                    uint32_t supportedCmdsLength =
                        M_BytesTo4ByteValue(reportAllOPs[0], reportAllOPs[1], reportAllOPs[2], reportAllOPs[3]) + 4;
                    for (; supportedCmdsIter < supportedCmdsLength; supportedCmdsIter += cmdDescriptorLength)
                    {
                        uint8_t  operationCode      = reportAllOPs[supportedCmdsIter];
                        uint16_t serviceAction      = M_BytesTo2ByteValue(reportAllOPs[supportedCmdsIter + 2],
                                                                          reportAllOPs[supportedCmdsIter + 3]);
                        bool     serviceActionValid = M_ToBool(reportAllOPs[supportedCmdsIter + 5] & BIT0);
                        eMLU     mlu = C_CAST(eMLU, get_bit_range_uint8(reportAllOPs[supportedCmdsIter + 5], 5, 4));
                        cmdDescriptorLength = (reportAllOPs[supportedCmdsIter + 5] & BIT1) ? 20 : 8;
                        switch (operationCode)
                        {
                        case WRITE_BUFFER_CMD:
                            if (serviceActionValid)
                            {
                                switch (serviceAction)
                                {
                                    // case SCSI_WB_DL_MICROCODE_TEMP_ACTIVATE:
                                case SCSI_WB_DL_MICROCODE_SAVE_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported   = true;
                                    supportedModes->fullBuffer                   = true;
                                    supportedModes->multipleLogicalUnitsAffected = mlu;
                                    break;
                                    // case SCSI_WB_DL_MICROCODE_OFFSETS_ACTIVATE:
                                case SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_ACTIVATE:
                                    supportedModes->downloadMicrocodeSupported = true;
                                    supportedModes->segmented                  = true;
                                    // In this format, we cannot determine minimum or maximum
                                    // transfer sizes. so set to max. Legacy: stored 0xFFFF for "not reported"
                                    // (a blocks-unit value), so both representations mean "no maximum".
                                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_C(0xFFFF));
                                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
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
                                case SCSI_WB_ACTIVATE_DEFERRED_MICROCODE: // not currently
                                                                          // handled since it is
                                                                          // assumed that this
                                                                          // will be present if
                                                                          // the deferred modes
                                                                          // are supported
                                default:
                                    break;
                                }
                            }
                            else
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
                        // TODO(WB16): when the transport layer lands the new Write Buffer 16 command support,
                        // add "case <opcode>:" here to set supportedModes->writeBuffer16Supported (guarded by
                        // fwdl_modes_is_V3). Do not hardcode a raw opcode until it is defined next to
                        // WRITE_BUFFER_CMD in the transport headers.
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
        }
        else
        {
            supportedModes->scsiInfoPossiblyIncomplete = true;
            // NVMe needs some special case here
            if (strncmp(device->drive_info.T10_vendor_ident, "NVMe", 4) == 0)
            {
                supportedModes->deferred                   = true;
                supportedModes->downloadMicrocodeSupported = true;
                supportedModes->fullBuffer                 = true;
                supportedModes->scsiInfoPossiblyIncomplete =
                    false; // setting this since we know it's NVMe, so we're pretty sure that this is
                           // what we'll have from SCSI translation
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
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
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
            }
        }
        safe_free_aligned(&reportAllOPs);
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Report_Op_Codes_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                                   ptrSupportedDLModes M_NONNULL supportedModes)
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
            // WRITE BUFFER lengths are raw byte values (never 512B block counts)
            uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6], writeBufSupReq.cdbUsageData[7],
                                                  writeBufSupReq.cdbUsageData[8]);
            if (length == UINT32_C(0xFFFFFF) || length == 0)
            {
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
            }
            else
            {
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, length);
                // the minimum is the lowest non-zero bit
                uint32_t counter = UINT32_C(0);
                while ((length & BIT0) == 0 && counter < UINT32_C(0xFFFFFF))
                {
                    length = length >> 1;
                    ++counter;
                }
                fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, 1 << counter);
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
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6], writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
                }
                else
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, length);
                    // the minimum is the lowest non-zero bit
                    uint32_t counter = UINT32_C(0);
                    while ((length & BIT0) == 0 && counter < UINT32_C(0xFFFFFF))
                    {
                        length = length >> 1;
                        ++counter;
                    }
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, 1 << counter);
                }
            }
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_DEFER;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->deferred = true;
                // set the min/max segment size from the cmd information bitfield
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6], writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                // WRITE BUFFER lengths are raw byte values (never 512B block counts)
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
                }
                else
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, length);
                    // the minimum is the lowest non-zero bit
                    uint32_t counter = UINT32_C(0);
                    while ((length & BIT0) == 0 && counter < UINT32_C(0xFFFFFF))
                    {
                        length = length >> 1;
                        ++counter;
                    }
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, 1 << counter);
                }
            }
            writeBufSupReq.serviceAction = SCSI_WB_DL_MICROCODE_OFFSETS_SAVE_SELECT_ACTIVATE_DEFER;
            writeBufSupport              = is_SCSI_Operation_Code_Supported(device, &writeBufSupReq);
            if (writeBufSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supportedModes->deferredSelectActivation = true;
                // set the min/max segment size from the cmd information bitfield
                // WRITE BUFFER lengths are raw byte values (never 512B block counts)
                uint32_t length = M_BytesTo4ByteValue(0, writeBufSupReq.cdbUsageData[6], writeBufSupReq.cdbUsageData[7],
                                                      writeBufSupReq.cdbUsageData[8]);
                if (length == UINT32_C(0xFFFFFF) || length == 0)
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, UINT32_MAX);
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, UINT32_C(0));
                }
                else
                {
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, true, length);
                    // the minimum is the lowest non-zero bit
                    uint32_t counter = UINT32_C(0);
                    while ((length & BIT0) == 0 && counter < UINT32_C(0xFFFFFF))
                    {
                        length = length >> 1;
                        ++counter;
                    }
                    fwdl_Set_Segment_Size_Limit(supportedModes, FWDL_LEGACY_SEGMENT_UNITS_BYTES, false, 1 << counter);
                }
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
static void get_SCSI_ReadBuffer_FWDL_Boundary(const tDevice* M_NONNULL      device,
                                              ptrSupportedDLModes M_NONNULL supportedModes)
{
    DECLARE_ZERO_INIT_ARRAY(uint8_t, offsetReq, 4);
    if (SUCCESS == scsi_Read_Buffer(device, 0x03, 0, 0, 4, offsetReq))
    {
        supportedModes->driveOffsetBoundary        = offsetReq[0];
        supportedModes->driveOffsetBoundaryInBytes = 1; // start with this
        if (supportedModes->driveOffsetBoundary > 0 && supportedModes->driveOffsetBoundary != 0xFF)
        {
            uint16_t counter = UINT16_C(0);
            while (counter < supportedModes->driveOffsetBoundary)
            {
                supportedModes->driveOffsetBoundaryInBytes = supportedModes->driveOffsetBoundaryInBytes << 1;
                ++counter;
            }
        }
        else
        {
            supportedModes->driveOffsetBoundaryInBytes = 1;
        }
    }
    else
    {
        // assume 512B boundaries unless vendor ID is NVMe, in which case assume 4k
        if (strncmp(device->drive_info.T10_vendor_ident, "NVMe", 4) == 0)
        {
            supportedModes->driveOffsetBoundaryInBytes = UINT32_C(4096);
            supportedModes->driveOffsetBoundary        = 12;
        }
        else
        {
            supportedModes->driveOffsetBoundaryInBytes = LEGACY_DRIVE_SEC_SIZE;
            supportedModes->driveOffsetBoundary        = 9;
        }
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static void get_Seagate_SCSI_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                  ptrSupportedDLModes M_NONNULL supportedModes)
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
                if (c3VPD[63] & BIT6)
                {
                    supportedModes->segmented = true;
                }
                // DO NOT turn the flag to false. It should already be false. If it was set to true, then the
                // drive has already reported it supports this mode some other way.
                if (c3VPD[82] & BIT6)
                {
                    supportedModes->deferred = true;
                }
                // DO NOT turn the flag to false. It should already be false. If it was set to true, then the
                // drive has already reported it supports this mode some other way.
            }
        }
        safe_free_aligned(&c3VPD);
    }
}

M_PARAM_RO(1)
M_PARAM_WO(2)
static eReturnValues get_SCSI_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                   ptrSupportedDLModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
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
            ret = get_SCSI_Report_All_Op_Codes_Supported_FWDL_Modes(device, supportedModes);
        }
    }
    get_SCSI_ReadBuffer_FWDL_Boundary(device, supportedModes);

    get_Seagate_SCSI_Supported_FWDL_Modes(device, supportedModes);
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
static eReturnValues set_Recommended_FWDL_Mode(const tDevice* M_NONNULL      device,
                                               ptrSupportedDLModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;
    // set the recommended download mode
    if (supportedModes->downloadMicrocodeSupported)
    {
        // if version < 2 use these old lookup methods
        if (supportedModes->version < SUPPORTED_FWDL_MODES_VERSION_V2)
        {
            // start low and work up to most recommended
            supportedModes->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_FULL);
            if (supportedModes->segmented)
            {
                supportedModes->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_SEGMENTED);
            }
            if (supportedModes->deferred &&
                !device->drive_info.passThroughHacks.scsiHacks.writeBufferNoDeferredDownload)
            {
                supportedModes->recommendedDownloadMode = C_CAST(eFirmwareUpdateMode, DL_FW_DEFERRED);
            }
        }
        else
        {
            supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE;
            if (!supportedModes->deferred ||
                device->drive_info.passThroughHacks.scsiHacks.writeBufferNoDeferredDownload)
            {
                // even older ATA drives have no choice, so set these modes when needed
                supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_SEGMENTED;
                if (!supportedModes->segmented)
                {
                    supportedModes->recommendedDownloadMode = FWDL_UPDATE_MODE_FULL;
                }
            }
        }
        supportedModes->recommendedSegmentSize =
            get_fwdl_segment_size(device, FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO, *supportedModes);
        if (fwdl_modes_is_V3(supportedModes))
        {
            supportedModes->recommendedTransferSizeBytes =
                C_CAST(uint32_t, supportedModes->recommendedSegmentSize) * UINT32_C(512);
        }
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1)
M_PARAM_RW(2)
OPENSEA_OPERATIONS_API eReturnValues get_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                              ptrSupportedDLModes M_NONNULL supportedModes)
{
    eReturnValues ret = SUCCESS;

    if (supportedModes != M_NULLPTR && supportedModes->version >= SUPPORTED_FWDL_MODES_VERSION_V1 &&
        supportedModes->size >= sizeof(supportedDLModesV1))
    {
        switch (get_Device_DriveType(device))
        {
        case ATA_DRIVE:
            ret = get_ATA_Supported_FWDL_Modes(device, supportedModes);
            break;
        case NVME_DRIVE:
            ret = get_NVMe_Supported_FWDL_Modes(device, supportedModes);
            break;
        case SCSI_DRIVE:
            ret = get_SCSI_Supported_FWDL_Modes(device, supportedModes);
            break;
        default:
            ret = NOT_SUPPORTED;
            break;
        }
        ret = set_Recommended_FWDL_Mode(device, supportedModes);
    }
    else
    {
        ret = BAD_PARAMETER;
    }

    return ret;
}

M_PARAM_RO(1)
M_PARAM_RO(2)
OPENSEA_OPERATIONS_API void show_Supported_FWDL_Modes(const tDevice* M_NONNULL      device,
                                                      ptrSupportedDLModes M_NONNULL supportedModes)
{

    if (supportedModes != M_NULLPTR && device != M_NULLPTR &&
        supportedModes->version >= SUPPORTED_FWDL_MODES_VERSION_V1 &&
        supportedModes->size >= sizeof(supportedDLModesV1))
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
        if (supportedModes->downloadMicrocodeSupported)
        {
            if (supportedModes->fullBuffer)
            {
                print_str("\tFull\n");
            }
            if (supportedModes->segmented)
            {
                print_str("\tSegmented");
                if (supportedModes->seagateDeferredPowerCycleActivate)
                {
                    print_str(" (requires power cycle to activate code)");
                }
                print_str("\n");
            }
            if (supportedModes->deferred)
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
            if (supportedModes->deferredSelectActivation) // SAS Only
            {
                print_str("\tDeferred - Select activation events\n");
                if (supportedModes->deferredPowerCycleActivationSupported ||
                    supportedModes->deferredHardResetActivationSupported ||
                    supportedModes->deferredVendorSpecificActivationSupported)
                {
                    print_str("\t    Supported Activation events:\n");
                    if (supportedModes->deferredPowerCycleActivationSupported)
                    {
                        print_str("\t\tPower Cycle\n");
                    }
                    if (supportedModes->deferredHardResetActivationSupported)
                    {
                        print_str("\t\tHard Reset\n");
                    }
                    if (supportedModes->deferredVendorSpecificActivationSupported)
                    {
                        print_str("\t\tVendor Specific\n");
                    }
                }
            }
            if (fwdl_modes_is_V3(supportedModes))
            {
                // V3: byte-valued limits are authoritative for V3 and later structures
                if (supportedModes->maxSegmentSizeBytes == UINT32_MAX)
                {
                    print_str("Maximum Transfer Size (Bytes): No maximum\n");
                }
                else
                {
                    printf("Maximum Transfer Size (Bytes): %" PRIu32 "\n", supportedModes->maxSegmentSizeBytes);
                }
                if (supportedModes->minSegmentSizeBytes == 0)
                {
                    print_str("Minimum Transfer Size (Bytes): No minimum\n");
                }
                else
                {
                    printf("Minimum Transfer Size (Bytes): %" PRIu32 "\n", supportedModes->minSegmentSizeBytes);
                }
                if (supportedModes->recommendedTransferSizeBytes == 0)
                {
                    print_str("Recommended Transfer Size (Bytes): Not determinable\n");
                }
                else
                {
                    printf("Recommended Transfer Size (Bytes): %" PRIu32 "\n",
                           supportedModes->recommendedTransferSizeBytes);
                }
                if (supportedModes->writeBuffer16Supported)
                {
                    print_str("Write Buffer 16 (64-bit offsets) supported: Yes\n");
                }
            }
            else
            {
                if (supportedModes->maxSegmentSize == UINT32_MAX)
                {
                    print_str("Maximum Segment Size (512B Blocks): No maximum\n");
                }
                else
                {
                    printf("Maximum Segment Size (512B Blocks): %" PRIu32 "\n", supportedModes->maxSegmentSize);
                }
                if (supportedModes->minSegmentSize == 0)
                {
                    print_str("Minimum Segment Size (512B Blocks): No minimum\n");
                }
                else
                {
                    printf("Minimum Segment Size (512B Blocks): %" PRIu32 "\n", supportedModes->minSegmentSize);
                }
                printf("Recommended Segment Size (512B Blocks): %" PRIu16 "\n",
                       supportedModes->recommendedSegmentSize);
            }
            // additional drive requirements
            printf("Buffer Offset required (Bytes): %" PRIu32 "\n", supportedModes->driveOffsetBoundaryInBytes);
            switch (supportedModes->codeActivation)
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
            if (supportedModes->firmwareSlotInfo.firmwareSlotInfoValid)
            {
                print_str("Firmware Slot Info:\n");
                for (uint8_t counter = UINT8_C(0); counter < supportedModes->firmwareSlotInfo.numberOfSlots; ++counter)
                {
// slot number, read only?, active slot?, next active slot?, firmware revision in that slot
#define FIRMWARE_SLOT_STRING_REVISION_LENGTH 14
                    DECLARE_ZERO_INIT_ARRAY(char, slotRevision, FIRMWARE_SLOT_STRING_REVISION_LENGTH);
                    printf("\tSlot %" PRIu8, counter + 1);
                    if ((counter + 1) == 1 && supportedModes->firmwareSlotInfo.slot1ReadOnly)
                    {
                        print_str(" (Read Only)");
                    }
                    if ((counter + 1) == supportedModes->firmwareSlotInfo.activeSlot)
                    {
                        print_str(" (Active)");
                    }
                    if (supportedModes->firmwareSlotInfo.nextSlotToBeActivated != 0 &&
                        (counter + 1) == supportedModes->firmwareSlotInfo.nextSlotToBeActivated)
                    {
                        print_str(" (Next Active)");
                    }
                    if (safe_strlen(supportedModes->firmwareSlotInfo.slotRevisionInfo[counter].revision))
                    {
                        if (0 != safe_strcpy(slotRevision, FIRMWARE_SLOT_STRING_REVISION_LENGTH,
                                             supportedModes->firmwareSlotInfo.slotRevisionInfo[counter].revision))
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
        if (supportedModes->scsiInfoPossiblyIncomplete)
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

static uint32_t get_fwdl_segment_size_from_os_limits(const tDevice* M_NONNULL device,
                                                     const uint32_t           currentUpdateLen,
                                                     const supportedDLModes   fwdlSupport,
                                                     const uint32_t           microcodelength)
{
    uint32_t updateLen = currentUpdateLen;
    if (currentUpdateLen == 0)
    {
        return updateLen; // If the current update length is 0, return 0 as no valid segment size can be determined.
    }
    // Now, in Windows make further adjustments to work with Windows properly.
#if defined(_WIN32)
    // device minimum in bytes; the legacy field is 512B blocks, the V3+ field is already bytes
    const uint32_t fwdlMinBytes = fwdl_modes_is_V3(&fwdlSupport) ? fwdlSupport.minSegmentSizeBytes
                                                                : fwdlSupport.minSegmentSize * UINT32_C(512);
    // API must be supported AND microcode length itself must be able to fit the alignment for us to do anything worthwhile here.
    if (device->os_info.fwdlIOsupport.fwdlIOSupported && (device->os_info.fwdlIOsupport.payloadAlignment != 0 && microcodelength % device->os_info.fwdlIOsupport.payloadAlignment == 0))
    {
        // first make sure that  we fit in the API's max length
        if (updateLen > device->os_info.fwdlIOsupport.maxXferSize)
        {
            if (device->os_info.fwdlIOsupport.maxXferSize > fwdlMinBytes)
            {
                updateLen = device->os_info.fwdlIOsupport.maxXferSize;
            }
            else
            {
                // Unlikely combination, but make no adjustments. This will not work with windows API
                // Later code doing the download should detect this and bypass it.
                return updateLen;
            }
        }
        // check if we can modify the length to meet this alignment requirement for ALL segments.
        // If the "remainder" will not fit, then DO NOTHING. The code issuing the download
        // automatically turns the Windows API off to deal with compatibility issues that are
        // already known to exist.
        // Need to check Windows API requirements as well as minimum segment size requirements for the device.
        if (microcodelength > 0 && (microcodelength % updateLen) == 0 && (updateLen % device->os_info.fwdlIOsupport.payloadAlignment) == 0)
        {
            // nothing more to do!
            // This microcode file and the current update length match all drive and API requirements
            return updateLen;
        }
        else if (microcodelength == 0 && (updateLen % device->os_info.fwdlIOsupport.payloadAlignment) == 0)
        {
            // If the microcode length is unknown, but the current update length meets the payload alignment requirement,
            // we can proceed with the current update length.
            // Essentially this is us guessing and without the actual file, we cannot make a better determination.
            return updateLen;
        }
        else if (updateLen > device->os_info.fwdlIOsupport.payloadAlignment)
        {
            if (updateLen % device->os_info.fwdlIOsupport.payloadAlignment != 0)
            {
                // currently set updateLen will not meet the payload alignment requirement
                // Need to adjust it to a value that will make sense.
                // This will adjust it to the nearest lower multiple of the payload alignment.
                updateLen -= updateLen % device->os_info.fwdlIOsupport.payloadAlignment;
                if (updateLen < fwdlMinBytes)
                {
                    updateLen = currentUpdateLen;
                }
            }
            // Now, if we know the total microcode length, we can ensure that all segments will be aligned properly.
            if (microcodelength > 0)
            {
                uint32_t remainder = microcodelength % updateLen;
                if (remainder != 0)
                {
                    // cannot necessarily just adjust this down at this point. Everything must be multiples of payload alignment.
                    // MAYBE the updateLen can be adjusted more, but we need to make sure to get a remainder of 0 AND
                    // preserve the alignment requirements.
                    // For now, simply restoring the currentUpdateLen since this is unlikely to be able to fit the API requirements properly.
                    updateLen = currentUpdateLen;
                }
                else
                {
                    // no remainder AND it meets alignment requirements means this is what should be used
                    return updateLen;
                }
            }
        }
        // No updateLen < payloadAlignment since this will automatically bypass the Windows API as it is incompatible.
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

//! \fn uint32_t fwdl_Round_Segment_Size_To_Boundary_V2(const tDevice* device, const uint32_t candidate, const supportedDLModes fwdlSupport)
//! \brief (V2 - legacy block-unit fields) Rounds a segment size candidate down to the drive's
//!        boundary requirement while keeping it valid against the device's minimum segment size.
//! \return 0 if no valid alignment exists for the candidate.
static uint32_t fwdl_Round_Segment_Size_To_Boundary_V2(const tDevice* M_NONNULL      device,
                                                       const uint32_t                 candidate,
                                                       const supportedDLModes         fwdlSupport)
{
    M_USE_UNUSED(device);
    const uint32_t minBytes = fwdlSupport.minSegmentSize * UINT32_C(512);
    const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
    // largest multiple of the drive's boundary at or below candidate. The boundary is a
    // device requirement whether it was device-reported, NVMe granularity-derived, or set
    // from OS rules, so it must never be relaxed. If that multiple is 0 or below the
    // device minimum, then NO multiple of this boundary exists in the valid range
    // [minBytes, candidate], so no compliant segment size exists.
    const uint32_t alignedTo = candidate - (candidate % boundary);
    if (alignedTo > 0 && alignedTo >= minBytes)
    {
        return alignedTo;
    }
    return 0;
}

//! \fn uint32_t fwdl_Round_Segment_Size_To_Boundary_V3(const tDevice* device, const uint32_t candidate, const supportedDLModes fwdlSupport)
//! \brief (V3 - byte-valued fields) V3 counterpart of fwdl_Round_Segment_Size_To_Boundary_V2, using the
//!        byte-valued minimum transfer size from supportedDLModes V3 and later structures.
//! \return 0 if no valid alignment exists for the candidate.
static uint32_t fwdl_Round_Segment_Size_To_Boundary_V3(const tDevice* M_NONNULL      device,
                                                       const uint32_t                 candidate,
                                                       const supportedDLModes         fwdlSupport)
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

//! \fn uint32_t fwdl_Pick_Compliant_Segment_Size_V2(uint32_t cap, uint32_t microcodelength, supportedDLModes fwdlSupport)
//! \brief (V2 - legacy block-unit fields) Selects the largest boundary-aligned segment size at or below
//!        cap with which microcodelength can be written such that every segment - including the partial
//!        final segment, which is issued as its own download command - meets the device minimum segment
//!        size.
//! \return The compliant size, or 0 if no compliant size exists at or below cap.
static uint32_t fwdl_Pick_Compliant_Segment_Size_V2(uint32_t           cap,
                                                    uint32_t           microcodelength,
                                                    const supportedDLModes fwdlSupport)
{
    const uint32_t minBytes = fwdlSupport.minSegmentSize * UINT32_C(512);
    const uint32_t boundary = M_Max(fwdlSupport.driveOffsetBoundaryInBytes, UINT32_C(1));
    uint32_t candidate       = cap - (cap % boundary);
    // step down in boundary increments. As the final partial segment is its own command,
    // its length (the remainder) must be 0 or at least the device minimum, just like a
    // full segment.
    while (candidate > 0 && candidate >= minBytes)
    {
        const uint32_t remainder = microcodelength % candidate;
        if (remainder == 0 || remainder >= minBytes)
        {
            return candidate;
        }
        // stop before candidate - boundary would underflow below 0
        if (candidate < boundary)
        {
            break;
        }
        candidate -= boundary;
    }
    return 0;
}

//! \fn uint32_t fwdl_Pick_Compliant_Segment_Size_V3(uint32_t cap, uint32_t microcodelength, supportedDLModes fwdlSupport)
//! \brief (V3 - byte-valued fields) V3 counterpart of fwdl_Pick_Compliant_Segment_Size_V2 using the
//!        byte-valued minimum transfer size.
//! \return The compliant size, or 0 if no compliant size exists at or below cap.
static uint32_t fwdl_Pick_Compliant_Segment_Size_V3(uint32_t             cap,
                                                    uint32_t             microcodelength,
                                                    const supportedDLModes fwdlSupport)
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

static uint32_t get_fwdl_segment_size_from_dev_limits_V2(const tDevice* M_NONNULL device,
                                                         supportedDLModes         fwdlSupport,
                                                         uint32_t                 microcodelength)
{
    uint32_t devXferSizeBytes = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE);
    if (devXferSizeBytes == 0)
    {
        return 0;
    }
    uint32_t updateLen = 0;
    if (fwdlSupport.minSegmentSize == 0 && fwdlSupport.maxSegmentSize == UINT32_MAX)
    {
        // No minimum or maximum required by the device, so make sure this will simply "just work"
        updateLen = devXferSizeBytes;
        if (microcodelength > 0)
        {
            // check how many segments this will need to do the full update
            // Attempt to choose a size that leaves no remainder if easy to adjust for...may or may not be possible
            // use driveOffsetBoundaryInBytes from fwdlSupport to make sure this makes sense.
            // This is mostly for SAS since it may not be 512 aligned like SATA requires or 4K aligned like NVMe requires
            if (microcodelength % updateLen == 0)
            {
                // no adjustment needed, but fall through to the boundary alignment check below
            }
            else
            {
                // find a length that more evenly divides the microcodelength
                if (microcodelength < updateLen)
                {
                    updateLen = microcodelength;
                }
                else
                {
                    uint32_t segmentCount = microcodelength / updateLen;
                    uint32_t adjusted = microcodelength / segmentCount;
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
        if ((fwdlSupport.minSegmentSize * 512) > devXferSizeBytes)
        {
            // the minimum requirement is greater than what is possible. This is not supportable on this OS/device combo.
            // So return a 0 to indicate this issue.
            return 0;
        }
        else
        {
            updateLen = M_Min(fwdlSupport.maxSegmentSize * 512, devXferSizeBytes);
        }
        if (microcodelength > 0)
        {
            // Since we know the actual microcode length, pick a segment size such that both the
            // full segments and the partial final segment meet the device min/max requirements.
            // Shrinking by the remainder alone is not enough, as it can leave the final segment
            // (or even the new full segments) smaller than the device minimum.
            updateLen = fwdl_Pick_Compliant_Segment_Size_V2(updateLen, microcodelength, fwdlSupport);
        }
    }
    // The file itself is never padded or modified - only the per-segment transfer size is adjusted here.
    // The math above can produce a size that is not aligned to the device's boundary requirement
    // (2^driveOffsetBoundary: 512 for SATA, 4K for NVMe, 2/512/4K for SAS), so round the segment
    // size DOWN to it. The partial final segment is issued separately by the download code, so
    // only the full segments need to be boundary aligned.
    if (updateLen > 0)
    {
        updateLen = fwdl_Round_Segment_Size_To_Boundary_V2(device, updateLen, fwdlSupport);
    }
    return updateLen;
}

static uint32_t get_fwdl_segment_size_from_dev_limits_V3(const tDevice* M_NONNULL device,
                                                         supportedDLModes         fwdlSupport,
                                                         uint32_t                 microcodelength)
{
    // V3 byte-valued limits: min in bytes (0 = none), max in bytes (UINT32_MAX = none).
    // Unlike the V2 legacy path, the SCSI discovery quirk (raw byte values in the block-unit fields)
    // cannot leak in, which is the whole point of the byte-valued fields.
    uint32_t devXferSizeBytes = get_Transfer_Size_For_Device(device, COMMAND_XFER_SIZE_TYPE_NATIVE);
    if (devXferSizeBytes == 0)
    {
        return 0;
    }
    const uint32_t minBytes = fwdlSupport.minSegmentSizeBytes;
    const uint32_t maxBytes = fwdlSupport.maxSegmentSizeBytes;
    uint32_t     updateLen  = 0;
    if (minBytes == 0 && maxBytes == UINT32_MAX)
    {
        // No minimum or maximum required by the device, so make sure this will simply "just work"
        updateLen = devXferSizeBytes;
        if (microcodelength > 0)
        {
            // same remainder-nice-fit adjustment as the V2 variant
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
            updateLen = fwdl_Pick_Compliant_Segment_Size_V3(updateLen, microcodelength, fwdlSupport);
        }
    }
    // round DOWN to the device's boundary requirement, same as the V2 variant
    if (updateLen > 0)
    {
        updateLen = fwdl_Round_Segment_Size_To_Boundary_V3(device, updateLen, fwdlSupport);
    }
    return updateLen;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API uint32_t get_fwdl_segment_size_for_microcode(const tDevice* M_NONNULL device,
                                                      uint32_t                 requestedSize,
                                                      supportedDLModes         fwdlSupport,
                                                      uint32_t                 microcodelength)
{
    uint32_t updateLen = requestedSize;
    // V3 and later structures carry the device limits in bytes; older ones use the legacy
    // block-unit fields (whose unit is protocol-dependent for them)
    const bool v3Limits = fwdl_modes_is_V3(&fwdlSupport);
    // Always allow overriding this automatic mode with the user's requested size!
    if (requestedSize == FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO)
    {
        updateLen = v3Limits ? get_fwdl_segment_size_from_dev_limits_V3(device, fwdlSupport, microcodelength)
                             : get_fwdl_segment_size_from_dev_limits_V2(device, fwdlSupport, microcodelength);

        updateLen = get_fwdl_segment_size_from_os_limits(device, updateLen, fwdlSupport, microcodelength);
        // OS limits may shrink the size further (or replace it), which can leave a segment
        // below the device minimum. When that happens, re-derive a compliant size at or below
        // the OS-allowed cap; a 0 result aborts the download with TRANSFER_SIZE_UNAVAILABLE.
        if (updateLen > 0 && microcodelength > 0)
        {
            const uint32_t minBytes = v3Limits ? fwdlSupport.minSegmentSizeBytes
                                               : fwdlSupport.minSegmentSize * UINT32_C(512);
            const uint32_t remainder = microcodelength % updateLen;
            if (updateLen < minBytes || (remainder != 0 && remainder < minBytes))
            {
                updateLen = v3Limits ? fwdl_Pick_Compliant_Segment_Size_V3(updateLen, microcodelength, fwdlSupport)
                                     : fwdl_Pick_Compliant_Segment_Size_V2(updateLen, microcodelength,
                                                                           fwdlSupport);
            }
        }
    }
    return updateLen;
}

M_PARAM_RO(1)
OPENSEA_OPERATIONS_API uint16_t get_fwdl_segment_size(const tDevice* M_NONNULL device,
                                                      uint16_t                 requestedSize,
                                                      supportedDLModes         fwdlSupport)
{
    return M_STATIC_CAST(uint16_t, get_fwdl_segment_size_for_microcode(device, M_STATIC_CAST(uint32_t, requestedSize) * UINT32_C(512), fwdlSupport, 0) / UINT32_C(512));
}
