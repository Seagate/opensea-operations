// SPDX-License-Identifier: MPL-2.0

//! \file firmware_download.h
//! \brief Defines functions and macros for performing firmware downloads to drives
//! \copyright
//! Do NOT modify or remove this copyright and license
//!
//! Copyright (c) 2012-2026 Seagate Technology LLC and/or its Affiliates, All Rights Reserved
//!
//! This software is subject to the terms of the Mozilla Public License, v. 2.0.
//! If a copy of the MPL was not distributed with this file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include "operations.h"
#include "operations_Common.h"

#if defined(__cplusplus)
extern "C"
{
#endif

    //! \brief Enumeration of modes that can be used for a firmware update in \a firmwareUpdateData
    //! \details This allows specifying which method to update a device firmware. Supported modes can be queried
    //! from most modern devices. Very old devices (SCSI-1) may not be able to report capabilities and you should assume
    //! only the "Full" update mode is supported. If a device is too old for the modern, standardized update commands, then
    //! firmware update support is vendor unique and this method will not work at all. For SCSI drives, this means it must
    //! support the "write buffer" command with modes specifying firmware updates/microcode updates. For ATA drives, this
    //! means it must support the "download microcode" command with appropriate modes for firmware updates.
    //! \note This is not exactly the same as the previous structure in cmds.h!
    //! It is recommended you use these value for the functions in firmware_download.h instead for the operation
    //! and it will translate them to the proper mode for you!
    typedef enum eFirmwareUpdateModeEnum
    {
        FWDL_UPDATE_MODE_ACTIVATE, //!< Specifies activating the firmware previously sent to the device with a deferred download mode.
        FWDL_UPDATE_MODE_FULL, //!< Specifies sending the firmware to the device in on single, long transfer. Not often compatible with OS's.
        FWDL_UPDATE_MODE_TEMP, //!< Specifies downloading for "temporary use". This is obsolete in modern standards. Not recommended for use.
        FWDL_UPDATE_MODE_SEGMENTED, //!< Specifies downloading the firmware in segments rather than a single long transfer. The final segment will activate the firmware immediately.
        FWDL_UPDATE_MODE_DEFERRED, //!< Specifies download the firmware in segments but does NOT activate it. Must be activated with a command or other specified action from the standard.
        //!< ATA and SCSI will activate with the activate command or a power cycle of the device. NVMe requires a specific commit action to activate.
        FWDL_UPDATE_MODE_DEFERRED_SELECT_ACTIVATE, //!< SAS Only! If this is used on ATA, the activation event can only be
                                                   //!< a power cycle. This is treated exactly the same as above on ATA.
        FWDL_UPDATE_MODE_DEFERRED_PLUS_ACTIVATE,   //!< not exactly the same as "segmented" but similar behavior. More
                                                   //!< appropriate for Win10+ updates using the Windows API.
        // FWDL_UPDATE_MODE_TEMP_SEGMENTED, //!< Specifies downloading the firmware for temporary use in segments rather than a single long transfer like \a FWDL_UPDATE_MODE_TEMP.
        /* insert new modes here before automatic! */
        FWDL_UPDATE_MODE_AUTOMATIC = 0xFF //!< Automatically selects the best possible mode for the firmware update using device and OS properties.
    } eFirmwareUpdateMode;

//! \def FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO
//! \brief automatically chooses the size for you based on drive reporting and
//! known OS limitations
#define FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO (0)

//! \def DEFAULT_FWDL_SEGMENT_SIZE
//! \brief Historically the default segment size used when \a FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO was
//! specified (64 x 512B = 32k per segment).
//! \deprecated No longer referenced by the library - automatic size selection now computes a
//! device/OS-compliant transfer size. Retained only for external callers that still use it.
#define DEFAULT_FWDL_SEGMENT_SIZE    (64)

//! \def FIRMWARE_UPDATE_DATA_VERSION
//! \brief The current version of the firmware update data structure.
#define FIRMWARE_UPDATE_DATA_VERSION 4

    //! \brief The input structure for \a firmware_Download function. This specifies all necessary parameters to
    //! complete a firmware update.
    //! \note This structure is versioned, and the \a version field must be set to \a FIRMWARE_UPDATE_DATA_VERSION.
    //! \note The \a size field must be set to \a sizeof(firmwareUpdateData).
    typedef struct s_firmwareUpdateData
    {
        size_t              size;        //!< set to sizeof(firmwareUpdateData)
        uint32_t            version;     //!< set to FIRMWARE_UPDATE_DATA_VERSION
        eFirmwareUpdateMode dlMode;      //!< The download mode to use for the firmware update. See
                                         //!< eFirmwareUpdateMode. \since V3 (V1/V2 structures used the legacy
                                         //!< eDownloadMode enum, which is translated before processing.)
        uint16_t            segmentSize; //!< \deprecated Size of segments to use when doing segmented, in 512B
                                         //!< blocks. If 0, the transfer size will be auto-selected from the
                                         //!< supported modes. Recommend using \a segmentSizeBytes instead.
        uint8_t* M_NULLABLE firmwareFileMem; //!< pointer to the firmware file read into memory to send to the drive.
        uint32_t firmwareMemoryLength;       //!< length of the memory the firmware file was read into. This should be a
                                             //!< multiple of the drive's reported offset boundary. Typically 512 or 4K bytes.
                                             //!< ATA image lengths must be a multiple of 512 bytes;
                                             //!< NVMe image lengths must be a multiple of 4 bytes.
        uint64_t avgSegmentDlTime;           //!< stores the average segment time for the download on completion
        uint64_t activateFWTime; //!< stores the amount of time it took to issue the last segment and activate the new
                                 //!< code (on segmented). On deferred this is only the time to activate.
        union
        {
            uint8_t firmwareSlot; //!< NVMe firmware slot to update to. 0 means the device will select the slot. Value must be within number of supported firmware slots on the device.
            uint8_t bufferID;     //!< SCSI bufferID to specify during the update. Typically set to 0 unless attempting to specify a firmware on a translated NVMe device.
        };
        bool existingFirmwareImage; //!< set to true means you are activating an existing firmware image in the specified
                                    //!< slot. - NVMe only
        bool ignoreStatusOfFinalSegment; //!< This is a legacy compatibility option. Some old drives do not return status
                                         //!< on the last segment, but the download is successful and this ignores the
                                         //!< failing status from the OS and reports SUCCESS when set to true.
        bool    forceCommitActionValid;  //!< NVMe only. Set to true when \a forceCommitAction is to be used to
                                         //!< override behavior. \since V2
        uint8_t forceCommitAction; //!< NVMe only. forceCommitActionValid must be true to use this. Must
                                   //!< match the NVMe specification for the action and must be supported by
                                   //!< the device. \since V2
        bool    disableResetAfterCommit; //!< NVMe only. Set to true to prevent this software from performing
                                         //!< a reset after the commit. Note: Only applicable to OS's where
                                         //!< this is controllable. Not controllable in Windows and possibly
                                         //!< others. \since V2
        uint32_t segmentSizeBytes; //!< Segment/transfer size in bytes. 0 = auto-select from the supported
                                   //!< modes. Authoritative for V4 consumers of the new library; use
                                   //!< set_firmwareUpdateSegmentSize() so the legacy segmentSize field is kept
                                   //!< in sync for older libraries (which ignore this field and read
                                   //!< segmentSize). ATA segment sizes must be a multiple of 512 bytes;
                                   //!< NVMe segment sizes must be a multiple of 4 bytes. \since V4
    } firmwareUpdateData;

    //! \brief This function takes a tDevice with a \a firmwareUpdateData structure that specifies how to
    //! perform the firmware update. See the \a firmwareUpdateData structure for details on the update parameters.
    //! \note ATA images are limited to the practical maximum of 33,553,920 bytes. SCSI images use the
    //! same practical limit unless the device reports a nonzero maximum via READ BUFFER mode 0Fh.
    //! This conservative default reflects normal segmented updates, where OS and transport limits
    //! generally prevent a maximum-length transfer at the largest command offset.
    //! SCSI downloads use WRITE BUFFER(10) when every command's offset and length fit its 24-bit
    //! fields. Otherwise WRITE BUFFER(16) is used only if the selected mode is reported supported.
    //! WRITE BUFFER(16) has a 64-bit offset and a 32-bit transfer length; the image length exposed
    //! by this API remains limited to 32 bits. OS and device limits may be smaller.
    //! The READ BUFFER transport does not report the actual response length; a successful short
    //! response may therefore produce an incorrect reported maximum.
    //! ATA per-command transfers are limited to 65535 512-byte sectors.
    //! Segment sizes larger than the image are reduced to the image length. When applicable,
    //! Windows firmware API limits may further reduce the segment size.
    //! In automatic mode, when SCSI mode Dh is selected without reported activation-command support,
    //! all advertised activation events are selected. Firmware may activate on any of those events;
    //! the meaning of a vendor-specific event is device-dependent.
    //! \param[in] device = file descriptor
    //! \param[in,out] options = pointer to struct with all the needed options for sending a firmware download.
    //! Updated on completion with the actual segment size used and timing information.
    //! \retval SUCCESS on successful completion
    //! \retval FAILURE is failed to update firmware or a command segment failed to issue
    //! \retval NOT_SUPPORTED firmware update is not supported on the device, automatic mode could not
    //! determine a supported download mode, or the device reported the firmware is incompatible.
    //! \retval POWER_CYCLE_REQUIRED activation requires a power cycle, or an automatic deferred download completed
    //! without reported activation-command support. In the latter case, activation after a power cycle is not guaranteed.
    //! \retval BAD_PARAMETER if an ATA or NVMe image or explicitly requested segment size is not aligned.
    //! \retval TRANSFER_SIZE_UNAVAILABLE if the image, segment offset, or segment length exceeds a command limit,
    //! or no usable automatic segment size can be selected.
    M_PARAM_RO(1)
    M_PARAM_RW(2)
    OPENSEA_OPERATIONS_API eReturnValues firmware_Download(const tDevice* M_NONNULL      device,
                                                           firmwareUpdateData* M_NONNULL options);

    //! \brief SCSI microcode activation enumeration according to SPC's Extended Inquiry Data VPD page
    //! \details This field defines how a device server activates microcode and establishes a unit attention
    //! condition during the processing of a Write Buffer command (10B/16B) with download mode set to
    //! 05h (full + activate) or 07h (segmented + activate).
    typedef enum eSCSIMicrocodeActivationEnum
    {
        SCSI_MICROCODE_ACTIVATE_NOT_INDICATED             = 0, //!< The device does not indicate how it handles microcode activation
        SCSI_MICROCODE_ACTIVATE_BEFORE_COMMAND_COMPLETION = 1, //!< The device activates microcode before completing the final write buffer command
        SCSI_MICROCODE_ACTIVATE_AFTER_EVENT               = 2, //!< The device activates microcode after a vendor specific event, power on event, or hard reset event
        SCSI_MICROCODE_ACTIVATE_RESERVED                  = 3  //!< This value is currently reserved for future use.
    } SCSIMicrocodeActivation;

    //! \brief ACTIVATED MICROCODE STATUS values from SPC-7 READ BUFFER mode 0Fh.
    typedef enum eSCSIActivatedMicrocodeStatus
    {
        SCSI_ACTIVATED_MICROCODE_STATUS_NOT_REPORTED = 0x00,
        SCSI_ACTIVATED_MICROCODE_STATUS_VALID = 0x01,
        SCSI_ACTIVATED_MICROCODE_STATUS_INVALID = 0x02,
        SCSI_ACTIVATED_MICROCODE_STATUS_NOT_FULL_IMAGE = 0x03,
        SCSI_ACTIVATED_MICROCODE_STATUS_RESERVED_FIRST = 0x04,
        SCSI_ACTIVATED_MICROCODE_STATUS_RESERVED_LAST = 0xFF
    } SCSIActivatedMicrocodeStatus;

    //! \brief REDUNDANT MICROCODE STATUS values from SPC-7 READ BUFFER mode 0Fh.
    typedef enum eSCSIRedundantMicrocodeStatus
    {
        SCSI_REDUNDANT_MICROCODE_STATUS_NOT_REPORTED = 0x00,
        SCSI_REDUNDANT_MICROCODE_STATUS_VALID_COPY = 0x01,
        SCSI_REDUNDANT_MICROCODE_STATUS_NO_VALID_COPY = 0x02,
        SCSI_REDUNDANT_MICROCODE_STATUS_NOT_FULL_IMAGE = 0x03,
        SCSI_REDUNDANT_MICROCODE_STATUS_RESERVED_FIRST = 0x04,
        SCSI_REDUNDANT_MICROCODE_STATUS_RESERVED_LAST = 0xFF
    } SCSIRedundantMicrocodeStatus;

    //! \brief DOWNLOAD MICROCODE STATUS values from SPC-7 READ BUFFER mode 0Fh.
    //! \note Restricted ranges are defined by SES; vendor-specific and reserved values are preserved.
    typedef enum eSCSIDownloadMicrocodeStatus
    {
        SCSI_DOWNLOAD_MICROCODE_STATUS_IDLE = 0x00,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SES_INTERIM_FIRST = 0x01,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SES_INTERIM_LAST = 0x1F,
        SCSI_DOWNLOAD_MICROCODE_STATUS_AWAITING_DATA = 0x21,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SAVING_FOR_ACTIVATION = 0x22,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SAVING_DEFERRED = 0x23,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_ACTIVATION_NOT_REPORTED = 0x30,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_HARD_RESET_OR_POWER_ON = 0x31,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_POWER_ON = 0x32,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_RESET_POWER_OR_OTHER = 0x33,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_ONLY = 0x34,
        SCSI_DOWNLOAD_MICROCODE_STATUS_DEFERRED_COMMAND_LU_ONLY_OR_OTHER = 0x35, //!< Command activation affects only this logical unit.
        SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_NONERROR_FIRST = 0x70,
        SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_NONERROR_LAST = 0x7F,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SES_ERROR_FIRST = 0x80,
        SCSI_DOWNLOAD_MICROCODE_STATUS_SES_ERROR_LAST = 0x8F,
        SCSI_DOWNLOAD_MICROCODE_STATUS_INVALID_COMMAND_FIELD = 0x90,
        SCSI_DOWNLOAD_MICROCODE_STATUS_INVALID_IMAGE = 0x91,
        SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_TIMEOUT = 0x92,
        SCSI_DOWNLOAD_MICROCODE_STATUS_INTERNAL_ERROR_NO_VALID_IMAGE = 0x93,
        SCSI_DOWNLOAD_MICROCODE_STATUS_INTERNAL_ERROR_VALID_IMAGE = 0x94,
        SCSI_DOWNLOAD_MICROCODE_STATUS_ACTIVATION_WITHOUT_DEFERRED_IMAGE = 0x95,
        SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_ERROR_FIRST = 0xF0,
        SCSI_DOWNLOAD_MICROCODE_STATUS_VENDOR_ERROR_LAST = 0xFF
    } SCSIDownloadMicrocodeStatus;

    enum {
        FIRMWARE_SLOT_REVISION_LEN = 9 //!< Length of the firmware slot revision string, including the null terminator
    };

    //! \brief Structure to hold firmware slot revision string and keep things simpler to access.
    typedef struct s_firmwareSlotRevision
    {
        char revision[FIRMWARE_SLOT_REVISION_LEN];
    } firmwareSlotRevision;

    enum {
        MAXIMUM_FIRMWARE_SLOTS = 7 //!< Maximum number of firmware slots supported. This comes from the NVMe specification. SAS/SATA is 1 slot only.
    };

    //! \brief Structure to hold firmware slot information and related flags.
    //! \details This contains various information about the firmware slots on a device. This is based off of fields from the
    //! NVMe specifications. Some fields may not be applicable to SAS or SATA devices.
    //! \note If firmware slot info changes, the supported modes data structure below must change version and size since
    //! this is only used in there right now-TJE
    typedef struct s_firmwareSlotInfo
    {
        bool                 firmwareSlotInfoValid; //!< must be true to be valid
        bool                 slot1ReadOnly; //!< indicates if slot 1 is read-only
        bool                 activateWithoutAResetSupported; //!< indicates if activation without a reset is supported
        uint8_t              numberOfSlots;         //!< from NVMe identify. Dictates how many of the \a slotRevisionInfo entries are valid/should be parsed as well.
        uint8_t              activeSlot;            //!< from NVMe firmware log page.
        uint8_t              nextSlotToBeActivated; //!< from the NVMe firmware log page, only valid if non-zero
        firmwareSlotRevision slotRevisionInfo[MAXIMUM_FIRMWARE_SLOTS]; //!< Firmware slot revision strings reported by the device. While 7 is a specification maximum, check \a numberOfSlots for device's actual maximum.
    } firmwareSlotInfo;

//! \def SUPPORTED_FWDL_MODES_VERSION
//! \brief Highest legacy/frozen version number for the supported download modes structures
//! (\a supportedDLModes: versions 1 and 2 are byte-identical). Deprecated by-value callers
//! may set either in their \a version field. The current layout uses
//! \a FWDL_MODES_SUPPORTED_VERSION instead.
#define SUPPORTED_FWDL_MODES_VERSION 2

    //! \brief Structure representing the supported download modes by a device, as of version 2.
    //! \details This layout is FROZEN for ABI compatibility: the legacy by-value segment size
    //! selectors take this exact layout so that already-compiled callers keep a compatible
    //! argument size even though the current structure has grown.
    //! The legacy by-value selectors accept versions 1 or 2 with a reported size at least
    //! sizeof(supportedDLModes), but only access this frozen layout. The legacy pointer-based
    //! APIs require the exact size for versions 1 and 2. Use the _V2 APIs for newer layouts.
    //! \deprecated Do not use. New code should use the current \a fwdlSupportedModes (
    //! FWDL_MODES_SUPPORTED_VERSION) structure with the pointer-based _V2 selectors.
    //! \note No compiler deprecation attribute here: MSVC C does not support one on types.
    typedef struct s_supportedDLModes
    {
        size_t   size;                   //!< set to sizeof(supportedDLModes)
        uint32_t version;                //!< set to 1 or 2 (SUPPORTED_FWDL_MODES_VERSION_V1 / V2)
        bool downloadMicrocodeSupported; //!< Set to true to indicate this device supports
                                         //!< updating firmware.
        bool     fullBuffer; //!< Specifies that the full image download in a single command is
                             //!< supported.
        bool     segmented; //!< Specifies that the segmented image download is supported.
        bool     deferred;  //!< Specifies that deferred download mode and the activate command
                             //!< is supported.
        bool     deferredSelectActivation; //!< SAS Only! Specifies that deferred activation mode
                                            //!< is supported where activation events are
                                            //!< configurable. (mode Dh in SPC)
        bool     seagateDeferredPowerCycleActivate; //!< Seagate-specific deferred power cycle
                                                    //!< activation support.
        bool     firmwareDownloadDMACommandSupported; //!< Indicates if the firmware download DMA
                                                      //!< command is supported. ATA only.
        bool     scsiInfoPossiblyIncomplete; //!< Indicates if the SCSI information may be
                                              //!< incomplete.
        bool     deferredPowerCycleActivationSupported;     //!< Deferred power cycle activation
                                                            //!< is supported.
        bool     deferredHardResetActivationSupported;      //!< Deferred hard reset activation is
                                                            //!< supported. SAS only.
        bool     deferredVendorSpecificActivationSupported; //!< Deferred vendor specific
                                                            //!< activation is supported. SAS only.
        uint32_t minSegmentSize; //!< \deprecated Minimum segment size in 512B blocks. May not be
                                   //!< accurate for SAS. Value of 0 means no minimum.
        uint32_t maxSegmentSize; //!< \deprecated Maximum segment size in 512B blocks. May not be
                                   //!< accurate for SAS. All F's means no maximum.
        uint16_t recommendedSegmentSize; //!< \deprecated Recommended segment size in 512B
                                          //!< blocks. UINT16_MAX means unavailable or not exactly
                                          //!< representable. Check SAS.
        uint8_t  driveOffsetBoundary;    //!< Drive offset boundary. This is 2^<value>.
        uint32_t driveOffsetBoundaryInBytes; //!< Drive offset boundary in bytes.
        eFirmwareUpdateMode     recommendedDownloadMode; //!< The recommended firmware update mode
                                                         //!< for this device and the OS currently
                                                         //!< in use.
        SCSIMicrocodeActivation codeActivation; //!< SAS Only field that describes how it handles
                                                 //!< the activation of new microcode.
        eMLU multipleLogicalUnitsAffected; //! This will only be set for multi-lun devices (SAS)
                                            //! and NVMe.
        firmwareSlotInfo      firmwareSlotInfo; //! NVMe firmware slot info.
    } supportedDLModes, *ptrSupportedDLModes;

//! \def FWDL_MODES_SUPPORTED_VERSION
//! \brief Version number for the current supported download modes structure
//! (\a fwdlSupportedModes), on its own version line independent of the legacy
//! \a SUPPORTED_FWDL_MODES_VERSION. The value is carried in the structure's \a version field;
//! \a size and \a version identify the layout.
//! \note Defined starting at 3 to ensure difference from legacy structure above
#define FWDL_MODES_SUPPORTED_VERSION 4


    //! \brief Structure representing the supported download modes by a device.
    //! \details Current-layout replacement for the frozen \a supportedDLModes typedef. The structure is
    //! versioned purely through its \a version and \a size fields; the type name carries no version
    //! suffix so a future rework never collides with a stale number. Segment size limits are byte-valued
    //! only - the legacy 512B block-unit fields from the older layouts are gone, and legacy (frozen)
    //! structures are translated to this layout by the library at every public entry point.
    //! \note The \a version field must be \a FWDL_MODES_SUPPORTED_VERSION and \a size must be
    //! sizeof(fwdlSupportedModes).
    typedef struct s_fwdlSupportedModes
    {
        size_t   size;                   //!< set to sizeof(fwdlSupportedModes)
        uint32_t version;                //!< set to FWDL_MODES_SUPPORTED_VERSION
        bool downloadMicrocodeSupported; //!< Set to true to indicate this device supports updating firmware. Only likely false on really old SCSI or ATA drives.
        bool     fullBuffer; //!< Specifies that the full image download in a single command is supported. Equivalent to \a FWDL_UPDATE_MODE_FULL
        bool     temporaryFullBuffer; //!< Specifies that a "temporary" full (do not save) firmware download is
                                      //!< supported. SAS only - from the microcode download modes (DMS) bit
                                      //!< field in the extended inquiry data page; always false elsewhere.
        bool     segmented; //!< Specifies that the segmented image download is supported. Equivalent to \a FWDL_UPDATE_MODE_SEGMENTED
        bool     temporarySegmented; //!< Specifies that a "temporary" segmented (do not save) firmware download
                                     //!< is supported. SAS only - from the DMS bit field in the extended
                                     //!< inquiry data page; always false elsewhere.
        bool     deferred;  //!< Specifies that deferred download mode is supported. Equivalent to \a FWDL_UPDATE_MODE_DEFERRED
        bool     deferredSelectActivation; //!< SAS Only! Specifies that deferred activation mode is supported where activation events are configurable. (mode Dh in SPC)
        bool     activateDeferred; //!< Specifies that an explicit activation of previously saved (deferred)
                                   //!< code is supported. SAS: from the DMS bit field in the extended
                                   //!< inquiry data page (defaults to true when deferred modes are reported).
                                   //!< SATA and NVMe: always true. Fallback lookups may adjust it.
        bool     seagateDeferredPowerCycleActivate; //!< Seagate-specific deferred power cycle activation support. This is for pre-ACS-3 devices with certain firmwares that supported \a FWDL_UPDATE_MODE_SEGMENTED as a deferred download where the only activation event is a power cycle.
        bool     firmwareDownloadDMACommandSupported; //!< Indicates if the firmware download DMA command is supported. Applicable to ATA only.
        bool     scsiInfoPossiblyIncomplete; //!< Indicates if the SCSI information may be incomplete. This may happen on older SCSI/SAS devices where it is not possible to absolutely confirm the supported modes of downloading firmware through standardized means and Vendor specific data is required to complete the support list with accuracy.
        bool     deferredPowerCycleActivationSupported;     //!< Indicates if deferred power cycle activation is supported. SATA will always set this to true.
        bool     deferredHardResetActivationSupported;      //!< Indicates if deferred hard reset activation is supported. SAS only.
        bool     deferredVendorSpecificActivationSupported; //!< Indicates if deferred vendor-specific activation is supported. SAS only.
        bool     writeBuffer16Supported; //!< SCSI only. At least one WRITE BUFFER(16) firmware download
                                          //!< mode was reported supported; the selected mode is checked separately.
        uint8_t reservedByte; //!< Reserved for future use, should be set to 0.
        uint32_t minSegmentSizeBytes; //!< Minimum transfer size in bytes. 0 = no minimum.
        uint32_t maxSegmentSizeBytes; //!< Maximum transfer size in bytes. UINT32_MAX = no maximum.
        uint32_t recommendedTransferSizeBytes; //!< Recommended transfer size in bytes. 0 = not determinable.
        uint32_t driveOffsetBoundaryInBytes; //!< Drive offset boundary in bytes. Automatic selection aligns
                                              //!< segment sizes to this boundary; a final SCSI segment may be shorter.
                                              //!< SCSI discovery returns 0 when only offset zero is representable.
        eFirmwareUpdateMode     recommendedDownloadMode; //!< The recommended firmware update mode for this device
                                                         //!< and the OS currently in use.
        SCSIMicrocodeActivation codeActivation; //!< SAS Only field that describes how it handles the activation
                                                 //!< of new microcode on FULL and Segmented modes.
        eMLU multipleLogicalUnitsAffected;      //! This will only be set for multi-lun devices (SAS). NVMe will set this since firmware updates affect all namespaces on the controller
        firmwareSlotInfo firmwareSlotInfo; //! NVMe firmware slot info. This may be unused on SAS/SATA or populate only a couple fields since these interfaces do not support multiple firmware slots.
        uint8_t padBytes[3]; //!< Padding to align the structure to 4 bytes after the firmwareslot info.
        bool additionalMicrocodeStatus; //!< SCSI: READ BUFFER mode 0Fh was reported as supported. \since V4
        bool microcodeStatusValid; //!< The following status fields were successfully read. \since V4
        uint8_t microcodeStatusBufferID; //!< Buffer ID for the status fields. \since V4
        SCSIActivatedMicrocodeStatus activatedMicrocodeStatus; //!< SPC activated microcode status. \since V4
        SCSIRedundantMicrocodeStatus redundantMicrocodeStatus; //!< SPC redundant microcode status. \since V4
        SCSIDownloadMicrocodeStatus downloadMicrocodeStatus; //!< SPC download microcode status. \since V4
        uint32_t downloadMicrocodeMaximumSize; //!< Maximum image size in bytes; 0 is treated as unknown. \since V4
        uint32_t downloadMicrocodeExpectedBufferOffset; //!< Next expected byte offset; UINT32_MAX means arbitrary. \since V4
    } fwdlSupportedModes, *ptrFwdlSupportedModes;

    //! \brief Sets the firmware download segment/transfer size on a version 4
    //! firmwareUpdateData structure, updating BOTH the new segmentSizeBytes field (authoritative
    //! for V4) and the legacy segmentSize field (in 512B blocks), so older libraries that only
    //! read segmentSize still honor the requested size when handed a V4 structure.
    //! \param[in,out] options = pointer to a version 4 firmwareUpdateData structure
    //! \param[in] segmentSizeBytes = segment/transfer size in bytes (e.g., 65536), or
    //! FIRMWARE_UPDATE_SEGMENT_SIZE_AUTO / 0 to let supported mode discovery auto-select a size
    M_PARAM_RW(1)
    OPENSEA_OPERATIONS_API void set_firmwareUpdateSegmentSize(firmwareUpdateData* M_NONNULL options,
                                                              uint32_t             segmentSizeBytes);

    //! \brief Discovers firmware download support using the frozen legacy layout.
    //! \deprecated Use get_Supported_FWDL_Modes_V2() with \a fwdlSupportedModes.
    M_DEPRECATED_REASON("Use get_Supported_FWDL_Modes_V2() with fwdlSupportedModes instead.")
    M_PARAM_RO(1)
    M_PARAM_RW(2)
    OPENSEA_OPERATIONS_API eReturnValues get_Supported_FWDL_Modes(const tDevice* M_NONNULL device,
                                                                  ptrSupportedDLModes M_NONNULL supportedModes);

    //! \brief Discovers the supported firmware information reported by the drive.
    //! \note For SAS/SCSI, this may not be accurate on older products that don't support the "report supported
    //! operation codes" command or do not return very good information on the supported "write buffer" modes as
    //! allowed in newer specifications on the extended inquiry VPD page.
    //! SCSI segment limits inferred from CDB usage data are estimates, not necessarily actual device limits.
    //! READ BUFFER mode 0Fh is issued for buffer ID 0 only when REPORT SUPPORTED OPERATION CODES
    //! reports that mode. A false additionalMicrocodeStatus does not prove that the mode is unsupported.
    //! \param[in] device tDevice to query
    //! \param[in] supportedModes pointer to a \a fwdlSupportedModes structure that will be filled in with valid
    //! information if this function completes successfully. Frozen version 1, 2 and 3 structures are
    //! still accepted and are translated from the current layout before return. Current-layout output
    //! fields are reset before discovery, so the same structure may be reused for another device.
    //! \retval SUCCESS on successful completion
    //! \retval FAILURE on failure
    //! \retval NOT_SUPPORTED if the device does not support getting this information
    M_PARAM_RO(1)
    M_PARAM_RW(2)
    OPENSEA_OPERATIONS_API eReturnValues get_Supported_FWDL_Modes_V2(const tDevice* M_NONNULL      device,
                                                                     ptrFwdlSupportedModes M_NONNULL supportedModes);

    //! \brief Prints firmware download support using the frozen legacy layout.
    //! \deprecated Use show_Supported_FWDL_Modes_V2() with \a fwdlSupportedModes.
    M_DEPRECATED_REASON("Use show_Supported_FWDL_Modes_V2() with fwdlSupportedModes instead.")
    M_PARAM_RO(1)
    M_PARAM_RO(2)
    OPENSEA_OPERATIONS_API void show_Supported_FWDL_Modes(const tDevice* M_NONNULL device,
                                                          ptrSupportedDLModes M_NONNULL supportedModes);

    //! \brief This function will print out the supported firmware information reported by the drive to stdout.
    //! \param[in] device tDevice used for the support query
    //! \param[in] supportedModes pointer to a supported download modes structure (current
    //! \a fwdlSupportedModes layout, or frozen version 1/2/3 layouts, which are translated
    //! internally) that has been filled in with valid information.
    M_PARAM_RO(1)
    M_PARAM_RO(2)
    OPENSEA_OPERATIONS_API void show_Supported_FWDL_Modes_V2(const tDevice* M_NONNULL      device,
                                                             ptrFwdlSupportedModes M_NONNULL supportedModes);

    //! \brief Calculates the appropriate transfer size for segmented and deferred download modes
    //! \details Uses what the device reports as well as the OS and driver to attempt to choose a
    //! best size to use for the download to the device.
    //! If the \a microcodelength is set to 0, it estimates on capabilities alone. If this is nonzero,
    //! then it chooses size based on capability and the total length of the file to ensure that
    //! all segments fit the transfer size requirements.
    //! \param[in] device = pointer to the device structure
    //! \param[in] requestedSize = requested transfer size in bytes, or zero for automatic selection.
    //! A nonzero request is capped at the image length when known.
    //! \param[in] fwdlSupport = the supported download modes and their constraints
    //! \param[in] microcodelength = the total length of the microcode to be downloaded in bytes
    //! \return the calculated transfer size in bytes. 0 is returned if it is not possible to meet device and OS
    //! requirements for the update.
    //! \deprecated Legacy ABI: \a fwdlSupport is passed by value and the parameter is frozen at the
    //! version 2 layout so already-compiled callers keep a compatible argument size. Use
    //! get_fwdl_segment_size_for_microcode_V2() instead.
    M_DEPRECATED_REASON("Legacy ABI: fwdlSupport is passed by value in the frozen version 2 layout; use get_fwdl_segment_size_for_microcode_V2() instead.")
    M_PARAM_RO(1)
    OPENSEA_OPERATIONS_API uint32_t get_fwdl_segment_size_for_microcode(const tDevice* M_NONNULL device,
                                                      uint32_t                 requestedSize,
                                                      supportedDLModes         fwdlSupport,
                                                      uint32_t                 microcodelength);

    //! \brief Calculates the appropriate transfer size for segmented and deferred download modes.
    //! \details Pointer-based replacement for get_fwdl_segment_size_for_microcode(). The supported
    //! modes are passed by pointer, so the current \a fwdlSupportedModes layout and the frozen
    //! version 1, 2 and 3 layouts are all accepted based on their \a size and \a version fields (the
    //! parameter is declared as a \a ptrFwdlSupportedModes pointer; \a size is the primary layout
    //! discriminator, with \a version as a secondary check). The \c _V2 suffix marks the second
    //! generation of this function (pointer-based, any supported layout) - it is not a
    //! supported-modes structure version.
    //! Automatic selection caps ATA transfers on non-IDE interfaces at 255 512-byte blocks
    //! unless the always-use-TPSIU passthrough hack is enabled. Explicit overrides bypass this cap.
    //! On Windows, automatic selection meets both device and firmware API alignment when possible.
    //! ATA and SCSI may use passthrough if the API limits cannot be met; NVMe returns 0 instead.
    //! \param[in] device = pointer to the device structure
    //! \param[in] requestedSize = requested transfer size in bytes, or zero for automatic selection.
    //! A nonzero request is capped at the image length when known.
    //! \param[in] fwdlSupport = pointer to a supported download modes structure with valid info for the device
    //! \param[in] microcodelength = the total length of the microcode to be downloaded in bytes
    //! \return the calculated transfer size in bytes. 0 is returned if it is not possible to meet device and OS
    //! requirements for the update.
    M_PARAM_RO(1)
    M_PARAM_RO(3)
    OPENSEA_OPERATIONS_API uint32_t get_fwdl_segment_size_for_microcode_V2(const tDevice* M_NONNULL device,
                                                       uint32_t                 requestedSize,
                                                       const ptrFwdlSupportedModes M_NONNULL fwdlSupport,
                                                       uint32_t                 microcodelength);

    //! \brief This function takes a device handle, requestedSize, and fwdlSupport, and finds the
    //! firmware download segment size that should work best with the given input values on this specific device.
    //! \param[in] device = tDevice used for the segment size query
    //! \param[in] requestedSize = requested transfer size in 512B blocks. If non-zero, this value is returned
    //! as-is (i.e., an override of auto-detection). If 0, the size is auto-selected from the supported modes.
    //! \param[in] fwdlSupport = version 2 supported DL modes structure with valid info for the device
    //! \return the selected segment size in 512B blocks. 0 if no size could meet the device and OS requirements,
    //! or if the selected byte size cannot be represented exactly in 16-bit 512B blocks.
    //! \deprecated Legacy ABI: \a fwdlSupport is passed by value and the parameter is frozen at the
    //! version 2 layout so already-compiled callers keep a compatible argument size. Use
    //! get_fwdl_segment_size_for_microcode_V2() with byte-valued sizes instead.
    M_DEPRECATED_REASON("Legacy ABI: fwdlSupport is passed by value in the frozen version 2 layout, and "
                        "512B block units are legacy; use get_fwdl_segment_size_for_microcode_V2() with byte sizes instead.")
    M_PARAM_RO(1)
    OPENSEA_OPERATIONS_API uint16_t get_fwdl_segment_size(const tDevice* M_NONNULL device,
                                                          uint16_t                 requestedSize,
                                                          supportedDLModes         fwdlSupport);

    //! \brief This function takes a device handle, requestedSize, and fwdlSupport, and finds the
    //! firmware download segment size that should work best with the given input values on this specific device.
    //! \details Pointer-based replacement for get_fwdl_segment_size(). The supported modes are passed
    //! by pointer, so the current \a fwdlSupportedModes layout and the frozen version 1, 2 and 3
    //! layouts are all accepted based on their \a size and \a version fields (the parameter is
    //! declared as a \a ptrFwdlSupportedModes pointer; \a size is the primary layout discriminator,
    //! with \a version as a secondary check since version numbers overlap between the current
    //! layout and the frozen legacy version 1). The \c _V2 suffix marks the second generation of
    //! this function (pointer-based, any supported layout) - it is not a supported-modes
    //! structure version.
    //! \param[in] device = tDevice used for the segment size query
    //! \param[in] requestedSize = requested transfer size in 512B blocks. If non-zero, this value is returned
    //! as-is (i.e., an override of auto-detection). If 0, the size is auto-selected from the supported modes.
    //! \param[in] fwdlSupport = pointer to a supported DL modes structure with valid info for the device
    //! \return the selected segment size in 512B blocks. 0 if no size could meet the device and OS requirements,
    //! or if the selected byte size cannot be represented exactly in 16-bit 512B blocks.
    //! \deprecated The 512B block-unit size is a legacy convention from the pre-byte layouts. Use
    //! get_fwdl_segment_size_for_microcode_V2() with byte-valued sizes instead.
    M_DEPRECATED_REASON("512B block units are legacy; use get_fwdl_segment_size_for_microcode_V2() with byte-sized "
                        "segments instead.")
    M_PARAM_RO(1)
    M_PARAM_RO(3)
    OPENSEA_OPERATIONS_API uint16_t get_fwdl_segment_size_V2(const tDevice* M_NONNULL device,
                                                            uint16_t                 requestedSize,
                                                            const ptrFwdlSupportedModes M_NONNULL fwdlSupport);
#if defined(__cplusplus)
}
#endif
