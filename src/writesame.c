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
// \file writesame.c
// \brief This file defines the functions related to the writesame command on a drive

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

#include "platform_helper.h"
#include "writesame.h"

M_PARAM_RO(1)
M_PARAM_WO(4)
OPENSEA_OPERATIONS_API bool is_Write_Same_Supported(const tDevice* M_NONNULL device,
                                                    M_ATTR_UNUSED uint64_t   startingLBA,
                                                    uint64_t                 requesedNumberOfLogicalBlocks,
                                                    uint64_t* M_NULLABLE     maxNumberOfLogicalBlocksPerCommand)
{
    bool supported = false;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        // for ata check identifying info
        if (is_ATA_Identify_Word_Valid(le16_to_host(device->drive_info.IdentifyData.ata.Word206)) &&
            le16_to_host(device->drive_info.IdentifyData.ata.Word206) & BIT2)
        {
            supported = true;
            // as far as I know, ATA drives don't have a limit so just return the range from the requested start and the
            // maxLBA of the device - TJE
            if (maxNumberOfLogicalBlocksPerCommand != M_NULLPTR)
            {
                *maxNumberOfLogicalBlocksPerCommand =
                    return_Device_MaxLba(device) + UINT64_C(1); // adding plus 1 because the range is zero indexed!
            }
        }
    }
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        // SCSI 2 added write same 10.
        // SBC2 added write same 16
        // SBC3 added max write same length to the block limits VPD page.
        // Can use report supported opcodes & MAYBE older inquiry cmdDT to try to figure out if the device definitely
        // supports the command or not.
        //   NOTE: SPC added cmdDT. SPC3 obsoletes this for report supported operation codes
        // Can use these to get a good idea if the command is supported or not for the request.
        // 16B max range is UINT32 (unless you can set zero as the range). 10B max range is UINT16 (unless zero can be
        // used as the range)

        // If SCSI 2, just say supported and we'll check sense data for an error later.
        // Otherwise try getting the report about if it is supported from cmdDT/report supported op.
        //   If these complete and show definitive support or definitive no support, we can easily decide how to
        //   proceed. If these don't work (not supported), then try checking the block limits page to see what it says.
        // If block limits shows zeros, assume support and report support/lack of support based on trying the command.

        // for scsi ask for supported op code and look for write same 16....we don't care about the 10 byte or
        // 32byte commands right now
        scsiOperationCodeInfoRequest writeSameSupReq;
        M_INITIALIZE_STRUCTURE(&writeSameSupReq, sizeof(scsiOperationCodeInfoRequest));
        writeSameSupReq.operationCode      = WRITE_SAME_16_CMD;
        writeSameSupReq.serviceActionValid = false;
        eSCSICmdSupport writeSameSupport   = is_SCSI_Operation_Code_Supported(device, &writeSameSupReq);
        if (writeSameSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
        {
            supported = true;
            if (maxNumberOfLogicalBlocksPerCommand != M_NULLPTR)
            {
                *maxNumberOfLogicalBlocksPerCommand = UINT32_MAX;
            }
        }
        else
        {
            writeSameSupReq.operationCode      = WRITE_SAME_10_CMD;
            writeSameSupReq.serviceActionValid = false;
            writeSameSupport                   = is_SCSI_Operation_Code_Supported(device, &writeSameSupReq);
            if (writeSameSupport == SCSI_CMD_SUPPORT_SUPPORTED_TO_SCSI_STANDARD)
            {
                supported = true;
                if (maxNumberOfLogicalBlocksPerCommand != M_NULLPTR)
                {
                    *maxNumberOfLogicalBlocksPerCommand = UINT32_MAX;
                }
            }
            else
            {
                if (maxNumberOfLogicalBlocksPerCommand != M_NULLPTR)
                {
                    *maxNumberOfLogicalBlocksPerCommand = UINT64_C(0);
                }
            }
            if (writeSameSupport == SCSI_CMD_SUPPORT_UNKNOWN && device->drive_info.scsiVersion >= SCSI_VERSION_SCSI2)
            {
                // Assume supported for SCSI 2
                supported = true;
                if (maxNumberOfLogicalBlocksPerCommand != M_NULLPTR)
                {
                    *maxNumberOfLogicalBlocksPerCommand = UINT16_MAX;
                }
                // TODO: we also need a way to set that a range of zero is supported...
            }
        }

        // SPC4 will have full block limits. Check for SPC2 and up since it's ambiguous about when exactly the
        // fields we want to check may have been supported by a given drive
        if (device->drive_info.scsiVersion >= SCSI_VERSION_SPC_2 && maxNumberOfLogicalBlocksPerCommand)
        {
            // also check the block limits vpd page to see what the maximum number of logical blocks is so that we
            // don't get in a trouble spot...(we may need chunk the write same command...ugh).
            uint8_t* blockLimits = C_CAST(uint8_t*, safe_calloc_aligned(VPD_BLOCK_LIMITS_LEN, sizeof(uint8_t),
                                                                        get_Device_IO_Minimum_Alignment(device)));
            if (blockLimits == M_NULLPTR)
            {
                perror("Error allocating memory to check block limits VPD page");
                return false;
            }
            if (SUCCESS == scsi_Inquiry(device, blockLimits, VPD_BLOCK_LIMITS_LEN, BLOCK_LIMITS, true, false))
            {
                uint16_t pageLength = M_BytesTo2ByteValue(blockLimits[2], blockLimits[3]);
                if (pageLength >= 0x3C) // earlier specs, this page was shorter
                {
                    bool wsnz = M_ToBool(blockLimits[4] & BIT0);
                    *maxNumberOfLogicalBlocksPerCommand =
                        M_BytesTo8ByteValue(blockLimits[36], blockLimits[37], blockLimits[38], blockLimits[39],
                                            blockLimits[40], blockLimits[41], blockLimits[42], blockLimits[43]);
                    if (*maxNumberOfLogicalBlocksPerCommand >= requesedNumberOfLogicalBlocks)
                    {
                        if (*maxNumberOfLogicalBlocksPerCommand > UINT32_MAX && wsnz)
                        {
                            // this case is that the drive supports a range LARGER than is allowed in a single
                            // command and a range must be specified...which is weird, but stupid.
                            supported = false;
                        }
                        else
                        {
                            supported = true;
                        }
                    }
                    else if (*maxNumberOfLogicalBlocksPerCommand == 0 &&
                             !wsnz) // checking for write-same non-zero bit. If this is set, then there SHOULD be a
                                    // limit listed. If not, then I guess this is not supported on this device-TJE
                    {
                        // Device does not report a limit. This can be a backwards-compatible thing, or it could
                        // mean the device supports any length. Because of this, call it supported since we don't
                        // have any reason to otherwise think write same is not supported.
                        supported = true;
                    }
                    else
                    {
                        // This case should only be hit when the requested range is larger than the device supports,
                        // or no max range was reported AND the WSNZ bit is set (meaning the command is not really
                        // supported)
                        supported = false;
                    }
                }
            }
            safe_free_aligned(&blockLimits);
        }
    }
    return supported;
}

// we need to know where we started at and the range in order to properly calculate progress
M_PARAM_RO(1)
M_PARAM_WO(2)
M_PARAM_WO(3)
OPENSEA_OPERATIONS_API eReturnValues get_Writesame_Progress(const tDevice* M_NONNULL device,
                                                            double* M_NONNULL        progress,
                                                            bool* M_NONNULL          writeSameInProgress,
                                                            uint64_t                 startingLBA,
                                                            uint64_t                 range)
{
    eReturnValues ret    = SUCCESS;
    *writeSameInProgress = false;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        // need to get status from SCT status command data
        uint8_t* sctStatusBuf = C_CAST(uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                                                     get_Device_IO_Minimum_Alignment(device)));
        if (sctStatusBuf == M_NULLPTR)
        {
            return MEMORY_FAILURE;
        }
        ret = send_ATA_SCT_Status(device, sctStatusBuf, LEGACY_DRIVE_SEC_SIZE);
        if (ret == SUCCESS)
        {
            uint16_t sctStatus = M_BytesTo2ByteValue(sctStatusBuf[15], sctStatusBuf[14]);
            uint8_t  sctState  = sctStatusBuf[10];
            if (sctState == SCT_STATE_SCT_COMMAND_PROCESSING_IN_BACKGROUND ||
                sctStatus ==
                    SCT_EXT_STATUS_SCT_COMMAND_PROCESSING_IN_BACKGROUND) // sct commmand processing in background
            {
                // check the action code says that it's a write same
                if (SCT_WRITE_SAME == M_BytesTo2ByteValue(sctStatusBuf[17], sctStatusBuf[16]))
                {
                    uint64_t currentLBA =
                        M_BytesTo8ByteValue(sctStatusBuf[47], sctStatusBuf[46], sctStatusBuf[45], sctStatusBuf[44],
                                            sctStatusBuf[43], sctStatusBuf[42], sctStatusBuf[41], sctStatusBuf[40]);
                    *writeSameInProgress = true;
                    currentLBA -= startingLBA;
                    if (range != 0)
                    {
                        *progress = (C_CAST(double, currentLBA) / C_CAST(double, range)) * 100.0;
                    }
                    else
                    {
                        *progress = C_CAST(double, currentLBA);
                    }
                }
            }
            else if (sctStatus == SCT_EXT_STATUS_OPERATION_WAS_TERMINATED_DUE_TO_DEVICE_SECURITY_BEING_LOCKED ||
                     sctStatus ==
                         SCT_EXT_STATUS_BACKGROUND_SCT_OPERATION_WAS_TERMINATED_BECAUSE_OF_AN_INTERRUPTING_HOST_COMMAND)
            {
                *writeSameInProgress = false;
                ret                  = ABORTED;
            }
            else
            {
                *writeSameInProgress = false;
            }
        }
        safe_free_aligned(&sctStatusBuf);
    }
    /*
    else if (get_Device_DriveType(device) == SCSI_DRIVE)
    {
        //request sense...hopefully we get something here....we don't, FYI. The drive doesn't report the write same
    progress at all. I'll leave this code in place anyways in case someone ever is interested in it, or progress
    reporting is added. - TJE
        //Not sure what we'll get for sense data, so we'll have to do some testing to make sure we get at least one of
    these
        //asc = 0x04, ascq = 0x07 - Logical Unit Not Ready, Operation In Progress
        //asc = 0x00, ascq = 0x16 - Operation In Progress
        //if the progress is reported, then we just have to return it... i think...
        uint8_t *senseData = M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(SPC3_SENSE_LEN, sizeof(uint8_t),
    get_Device_IO_Minimum_Alignment(device))); if (senseData == M_NULLPTR)
        {
            return MEMORY_FAILURE;
        }
        uint8_t asc = UINT8_C(0);
        uint8_t ascq = UINT8_C(0);
        uint8_t senseKey = UINT8_C(0);
        uint8_t fru = UINT8_C(0);
        ret = scsi_Request_Sense_Cmd(device, false, senseData, SPC3_SENSE_LEN);//get fixed format sense data to make
    this easier to parse the progress from. get_Sense_Key_ASC_ASCQ_FRU(&senseData[0], SPC3_SENSE_LEN, &senseKey, &asc,
    &ascq, &fru); if (VERBOSITY_BUFFERS <= device->deviceVerbosity)
        {
            print_str("\n\tSense Data:\n");
            print_Data_Buffer(&senseData[0], SPC3_SENSE_LEN, false);
        }
        if (ret == SUCCESS || ret == IN_PROGRESS)
        {
            *progress = M_BytesTo2ByteValue(senseData[16], senseData[17]);//sense key specific information
            if (asc == 0x04 && ascq == 0x07) //this is making sure that something is in progress
            {
                *writeSameInProgress = true;
            }
            else if (asc == 0x00 && ascq == 0x16)
            {
                *writeSameInProgress = true;
            }
            *progress = get_SCSI_Progress_Indicator_PercentD(*progress);
        }
        safe_free_aligned(&senseData);
    }
    */
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}

M_PARAM_RO(1) OPENSEA_OPERATIONS_API eReturnValues show_Write_Same_Current_LBA(const tDevice* M_NONNULL device)
{
    eReturnValues ret        = SUCCESS;
    uint64_t      currentLBA = UINT64_C(0);
    uint16_t      sctStatus  = SCT_STATE_ACTIVE_WAITING_FOR_COMMAND;
    if (get_Device_DriveType(device) == ATA_DRIVE)
    {
        // need to get status from SCT status command data
        uint8_t* sctStatusBuf = C_CAST(uint8_t*, safe_calloc_aligned(LEGACY_DRIVE_SEC_SIZE, sizeof(uint8_t),
                                                                     get_Device_IO_Minimum_Alignment(device)));
        if (sctStatusBuf == M_NULLPTR)
        {
            return MEMORY_FAILURE;
        }
        ret = send_ATA_SCT_Status(device, sctStatusBuf, LEGACY_DRIVE_SEC_SIZE);
        if (ret == SUCCESS)
        {
            sctStatus        = M_BytesTo2ByteValue(sctStatusBuf[15], sctStatusBuf[14]);
            uint8_t sctState = sctStatusBuf[10];
            if (sctState == SCT_STATE_SCT_COMMAND_PROCESSING_IN_BACKGROUND ||
                sctStatus ==
                    SCT_EXT_STATUS_SCT_COMMAND_PROCESSING_IN_BACKGROUND) // sct commmand processing in background
            {
                // check the action code says that it's a write same
                if (SCT_WRITE_SAME == M_BytesTo2ByteValue(sctStatusBuf[17], sctStatusBuf[16]))
                {
                    currentLBA =
                        M_BytesTo8ByteValue(sctStatusBuf[47], sctStatusBuf[46], sctStatusBuf[45], sctStatusBuf[44],
                                            sctStatusBuf[43], sctStatusBuf[42], sctStatusBuf[41], sctStatusBuf[40]);
                    ret = IN_PROGRESS;
                }
            }
            else if (sctStatus == SCT_EXT_STATUS_OPERATION_WAS_TERMINATED_DUE_TO_DEVICE_SECURITY_BEING_LOCKED ||
                     sctStatus ==
                         SCT_EXT_STATUS_BACKGROUND_SCT_OPERATION_WAS_TERMINATED_BECAUSE_OF_AN_INTERRUPTING_HOST_COMMAND)
            {
                ret = ABORTED;
            }
        }
        else
        {
            if (!is_Write_Same_Supported(device, 0, 0, M_NULLPTR))
            {
                ret = NOT_SUPPORTED;
            }
        }
        safe_free_aligned(&sctStatusBuf);
    }
    else // SCSI Drive doesn't tell us
    {
        ret = NOT_SUPPORTED;
    }

    switch (ret)
    {
    case SUCCESS:
        // not in progress or completed successfully
        print_str("\tA Write same is not currently in progress or has completed successfully\n");
        break;
    case IN_PROGRESS:
        // currently running. Current LBA = %llu, calculate progress with this formula:
        printf("\tA Write same is currently processing LBA %" PRIu64 "\n", currentLBA);
        print_str("\tTo calculate write same progress, use the following formula:\n");
        printf("\t\t( %" PRIu64 " - startLBA ) / range\n", currentLBA);
        break;
    case ABORTED:
        // Write same was aborted by host or due to ata security being locked
        print_str("\tA write same was aborted due to ");
        if (sctStatus == SCT_EXT_STATUS_OPERATION_WAS_TERMINATED_DUE_TO_DEVICE_SECURITY_BEING_LOCKED)
        {
            print_str("device being security locked\n");
        }
        else if (sctStatus ==
                 SCT_EXT_STATUS_BACKGROUND_SCT_OPERATION_WAS_TERMINATED_BECAUSE_OF_AN_INTERRUPTING_HOST_COMMAND)
        {
            print_str("interupting host command\n");
        }
        else
        {
            print_str("unknown reason\n");
        }
        break;
    case NOT_SUPPORTED:
        // getting progress is not supported
        print_str("\tWrite same progress not available on this device\n");
        break;
    default:
        // failed to get progress
        print_str("\tAn error occured while trying to retrieve write same progress\n");
        break;
    }
    return ret;
}

M_PARAM_RO(1)
M_NONNULL_IF_NONZERO_PARAM(5, 6)
M_PARAM_RO_SIZE(5, 6)
OPENSEA_OPERATIONS_API eReturnValues writesame(const tDevice* M_NONNULL device,
                                               uint64_t                 startingLba,
                                               uint64_t                 numberOfLogicalBlocks,
                                               bool                     pollForProgress,
                                               uint8_t* M_NULLABLE      pattern,
                                               uint32_t                 patternLength)
{
    eReturnValues ret               = UNKNOWN;
    uint64_t      maxWriteSameRange = UINT64_C(0);
    // Overflow-safe range end: a user start+count near UINT64_MAX must never wrap back to a small LBA.
    bool          rangeDoesntOverflow    = (startingLba > UINT64_MAX - numberOfLogicalBlocks);
    uint64_t      rangeEnd               = rangeDoesntOverflow ? UINT64_MAX : (startingLba + numberOfLogicalBlocks);
    bool          coversWholeDrive       = (rangeEnd == (return_Device_MaxLba(device) + UINT64_C(1)));
    // first check if the device supports the write same command
    if (is_Write_Same_Supported(device, startingLba, numberOfLogicalBlocks, &maxWriteSameRange) &&
        (maxWriteSameRange >= numberOfLogicalBlocks || maxWriteSameRange == 0 || coversWholeDrive))
    {
        uint32_t zeroPatternBufLen = UINT32_C(0);
        uint8_t* zeroPatternBuf    = M_NULLPTR;
        if (get_Device_DriveType(device) != ATA_DRIVE)
        {
            if (!pattern && patternLength != get_Device_BlockSize(device))
            {
                // only allocate this memory for SCSI drives because they need a sector telling what to use as a
                // pattern, whereas ATA has a feature that does not require this, and why bother sending an extra
                // command/data transfer when it isn't neded for our application
                zeroPatternBufLen = get_Device_BlockSize(device);
                zeroPatternBuf =
                    M_REINTERPRET_CAST(uint8_t*, safe_calloc_aligned(zeroPatternBufLen, sizeof(uint8_t),
                                                                     get_Device_IO_Minimum_Alignment(device)));
                if (zeroPatternBuf == M_NULLPTR)
                {
                    // Without the zero sector there is no valid data source for write same; bail instead of
                    // sending the command with no data at all
                    perror("Error allocating logical sector sized buffer for zero pattern\n");
                    return MEMORY_FAILURE;
                }
            }
            if (coversWholeDrive) // adding 1 since a FULL write same should be every
                                  // sector including the maxLBA due to zero indexing.
            {
                // in this case, erasing the whole drive is requested. To do this on SAS/SCSI, set the range to zero.
                // NOTE: This *might* not work, but it's not super straight forward to check this. - TJE
                numberOfLogicalBlocks = 0;
            }
        }
        // start the write same for the requested range
        if (get_Device_DriveType(device) == ATA_DRIVE)
        {
            os_Get_Exclusive(M_CONST_CAST(tDevice*, device));
        }
        os_Lock_Device(device);
        if (pattern && patternLength == get_Device_BlockSize(device))
        {
            ret = write_Same(device, startingLba, numberOfLogicalBlocks,
                             pattern); // null for the pattern means we'll write a bunch of zeros
        }
        else
        {
            ret = write_Same(device, startingLba, numberOfLogicalBlocks,
                             zeroPatternBuf); // null for the pattern means we'll write a bunch of zeros
        }
        // if the user wants us to poll for progress, then start polling
        if (ret == SUCCESS && pollForProgress && get_Device_DriveType(device) == ATA_DRIVE)
        {
            double   percentComplete     = 0.0;
            bool     writeSameInProgress = true;
            uint32_t delayTime           = UINT32_C(1);
            uint64_t numberOfMebibytes   = (numberOfLogicalBlocks * get_Device_BlockSize(device)) / 1048576;
            if (numberOfMebibytes > 180)
            {
                if (numberOfMebibytes > 180 && numberOfMebibytes < 10800)
                {
                    delayTime = 5; // once every 5 seconds
                }
                else if (numberOfMebibytes >= 10800 && numberOfMebibytes < 108000)
                {
                    delayTime = 30; // once every 30 seconds
                }
                else // change to every 5 minutes
                {
                    delayTime = 300; // once every 5 minutes
                }
            }
            if (device->deviceVerbosity > VERBOSITY_QUIET)
            {
                uint8_t minutes = UINT8_C(0);
                uint8_t seconds = UINT8_C(0);
                print_str("Write same progress will be updated every");
                convert_Seconds_To_Displayable_Time(delayTime, M_NULLPTR, M_NULLPTR, M_NULLPTR, &minutes, &seconds);
                print_Time_To_Screen(M_NULLPTR, M_NULLPTR, M_NULLPTR, &minutes, &seconds);
                print_str("\n");
            }
            // keep the USB bus from entering idle power mode during the progress waits; failures are
            // not fatal. same pattern as poll_DST_Progress
            os_Disable_Idle_Power(device);
            delay_Seconds(1); // delay one second before we start polling to let the drive get started
            while (writeSameInProgress)
            {
                double lastPercentComplete = percentComplete;
                ret = get_Writesame_Progress(device, &percentComplete, &writeSameInProgress, startingLba,
                                             numberOfLogicalBlocks);
                if (SUCCESS == ret)
                {
                    if (device->deviceVerbosity > VERBOSITY_QUIET)
                    {
                        if (lastPercentComplete > 0 && writeSameInProgress == false)
                        {
                            print_str("\tWrite Same progress: 100.00%\n");
                        }
                        else
                        {
                            printf("\tWrite Same progress: %3.2f%%\n", percentComplete);
                        }
                    }
                }
                else
                {
                    break;
                }
                delay_Seconds(delayTime);
            }
            os_Restore_Idle_Power(device);
        }
        os_Unlock_Device(device);
        safe_free_aligned(&zeroPatternBuf);
    }
    else
    {
        ret = NOT_SUPPORTED;
    }
    return ret;
}
