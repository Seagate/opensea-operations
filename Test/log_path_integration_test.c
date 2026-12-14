// SPDX-License-Identifier: MPL-2.0

#include "logs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(OPENSEA_BINARY_DEVICE_LOG_POLICY_API)

static int      open_failure;
static unsigned open_calls;

eReturnValues __real_create_And_Open_Secure_Binary_Device_Log_File(
    const char* identifier, size_t identifier_len, secureFileInfo** file, eLogFileNamingConvention naming,
    const char* path, size_t path_len, const char* name, size_t name_len, const char* extension, size_t extension_len);
eReturnValues __wrap_create_And_Open_Secure_Binary_Device_Log_File(
    const char* identifier, size_t identifier_len, secureFileInfo** file, eLogFileNamingConvention naming,
    const char* path, size_t path_len, const char* name, size_t name_len, const char* extension, size_t extension_len);
eReturnValues __wrap_send_ATA_Read_Log_Ext_Cmd(const tDevice* device, uint8_t address, uint16_t page, uint8_t* data,
                                               uint32_t size, uint16_t feature);
eReturnValues __wrap_ata_SMART_Read_Log(const tDevice* device, uint8_t address, uint8_t* data, uint32_t size);
eReturnValues __wrap_scsi_Log_Sense_Cmd(const tDevice* device, bool save, uint8_t control, uint8_t page, uint8_t subpage,
                                       uint16_t pointer, uint8_t* data, uint16_t size);

eReturnValues __wrap_create_And_Open_Secure_Binary_Device_Log_File(
    const char* identifier, size_t identifier_len, secureFileInfo** file, eLogFileNamingConvention naming,
    const char* path, size_t path_len, const char* name, size_t name_len, const char* extension, size_t extension_len)
{
    ++open_calls;
    if (open_failure == 1)
    {
        *file = NULL;
        return MEMORY_FAILURE;
    }
    if (open_failure == 2)
    {
        *file = calloc(1, sizeof(**file));
        if (*file == NULL)
        {
            return MEMORY_FAILURE;
        }
        (*file)->error = SEC_FILE_INSECURE_PATH;
        return INSECURE_PATH;
    }
    return __real_create_And_Open_Secure_Binary_Device_Log_File(identifier, identifier_len, file, naming, path, path_len,
                                                               name, name_len, extension, extension_len);
}

eReturnValues __wrap_send_ATA_Read_Log_Ext_Cmd(const tDevice* device, uint8_t address, uint16_t page, uint8_t* data,
                                               uint32_t size, uint16_t feature)
{
    (void)device;
    (void)page;
    (void)feature;
    memset(data, address == 0 ? 0 : 0xa5, size);
    if (address == 0 && size > 0x22)
    {
        data[0x22] = 1;
    }
    return SUCCESS;
}

eReturnValues __wrap_ata_SMART_Read_Log(const tDevice* device, uint8_t address, uint8_t* data, uint32_t size)
{
    return __wrap_send_ATA_Read_Log_Ext_Cmd(device, address, 0, data, size, 0);
}

eReturnValues __wrap_scsi_Log_Sense_Cmd(const tDevice* device, bool save, uint8_t control, uint8_t page, uint8_t subpage,
                                       uint16_t pointer, uint8_t* data, uint16_t size)
{
    (void)device;
    (void)save;
    (void)control;
    (void)subpage;
    (void)pointer;
    memset(data, 0, size);
    if (size >= 4)
    {
        data[0] = page;
        data[3] = 1;
    }
    if (size > 4)
    {
        data[4] = page == 0 ? 0x0d : 0xab;
    }
    return SUCCESS;
}

static int inspect_output(const char* directory, size_t expected_size, bool ata)
{
    DIR* dir = opendir(directory);
    if (dir == NULL)
    {
        perror("open output directory");
        return 1;
    }
    int            failures = 0;
    unsigned       entries  = 0;
    struct dirent* entry;
    for (;;)
    {
        errno = 0;
        entry = readdir(dir);
        if (entry == NULL)
        {
            if (errno != 0)
            {
                perror("read output directory");
                ++failures;
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
        {
            continue;
        }
        ++entries;
        int fd = openat(dirfd(dir), entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat attrs;
        unsigned char buffer[512];
        ssize_t size = fd >= 0 ? read(fd, buffer, sizeof(buffer)) : -1;
        if (fd < 0 || fstat(fd, &attrs) != 0 || !S_ISREG(attrs.st_mode) || attrs.st_uid != geteuid() ||
            (attrs.st_mode & (S_IRWXG | S_IRWXO)) != 0 || size != (ssize_t)expected_size ||
            attrs.st_size != (off_t)expected_size)
        {
            fprintf(stderr, "Invalid output file in %s\n", directory);
            ++failures;
        }
        else if (ata)
        {
            for (size_t i = 0; i < expected_size; ++i)
            {
                if (buffer[i] != 0xa5)
                {
                    fprintf(stderr, "Incorrect ATA output bytes\n");
                    ++failures;
                    break;
                }
            }
        }
        else if (buffer[0] != 0x0d || buffer[1] != 0 || buffer[2] != 0 || buffer[3] != 1 || buffer[4] != 0xab)
        {
            fprintf(stderr, "Incorrect SCSI output bytes\n");
            ++failures;
        }
        if (fd >= 0 && close(fd) != 0)
        {
            perror("close output");
            ++failures;
        }
        if (unlinkat(dirfd(dir), entry->d_name, 0) != 0)
        {
            perror("remove output");
            ++failures;
        }
    }
    if (closedir(dir) != 0 || entries != 1)
    {
        fprintf(stderr, "Expected exactly one output file in %s\n", directory);
        ++failures;
    }
    return failures;
}

int main(void)
{
    struct stat attrs;
    if (stat("/tmp", &attrs) != 0 || attrs.st_uid != 0 || (attrs.st_mode & S_ISVTX) == 0 ||
        (attrs.st_mode & (S_IWGRP | S_IWOTH)) == 0)
    {
        fprintf(stderr, "SKIP: /tmp is not a root-owned writable sticky directory\n");
        return 77;
    }
    if (lstat("/etc/opensea/path-security.conf", &attrs) == 0 || errno != ENOENT)
    {
        fprintf(stderr, "SKIP: host path-security policy may affect this test\n");
        return 77;
    }
    char root[] = "/tmp/opensea-logs-test-XXXXXX";
    if (mkdtemp(root) == NULL)
    {
        perror("create test directory");
        return 1;
    }
    char ata[sizeof(root) + 8];
    char scsi[sizeof(root) + 8];
    char bad[sizeof(root) + 8];
    int  failures  = 0;
    bool have_ata  = false;
    bool have_scsi = false;
    bool have_bad  = false;
    tDevice device = {0};
    secureFileInfo* json = NULL;
    eReturnValues json_result;
    if (snprintf(ata, sizeof(ata), "%s/ata", root) < 0 || snprintf(scsi, sizeof(scsi), "%s/scsi", root) < 0 ||
        snprintf(bad, sizeof(bad), "%s/bad", root) < 0)
    {
        fprintf(stderr, "Cannot format output fixture paths\n");
        failures = 1;
        goto cleanup;
    }
    if (mkdir(ata, 0700) != 0)
    {
        perror("create ATA fixture");
        failures = 1;
        goto cleanup;
    }
    have_ata = true;
    if (mkdir(scsi, 0700) != 0)
    {
        perror("create SCSI fixture");
        failures = 1;
        goto cleanup;
    }
    have_scsi = true;
    if (mkdir(bad, 0700) != 0)
    {
        perror("create insecure fixture");
        failures = 1;
        goto cleanup;
    }
    have_bad = true;
    if (chmod(bad, 0777) != 0)
    {
        perror("make fixture insecure");
        failures = 1;
        goto cleanup;
    }
    device.drive_info.drive_type = ATA_DRIVE;
    device.drive_info.ata_Options.generalPurposeLoggingSupported = true;
    device.os_info.minimumAlignment = sizeof(void*);

    if (get_ATA_Log(&device, 0x11, "ATA_TEST", "bin", true, false, false, NULL, 0, ata, 512, 0) != SUCCESS)
    {
        fprintf(stderr, "ATA output failed under sticky ancestor\n");
        ++failures;
    }
    failures += inspect_output(ata, 512, true);
    if (get_SCSI_Log(&device, 0x0d, 0, "SCSI_TEST", "bin", false, NULL, 0, scsi) != SUCCESS)
    {
        fprintf(stderr, "SCSI output failed under sticky ancestor\n");
        ++failures;
    }
    failures += inspect_output(scsi, 5, false);
    if (get_ATA_Log(&device, 0x11, "BAD_TEST", "bin", true, false, false, NULL, 0, bad, 512, 0) != INSECURE_PATH)
    {
        fprintf(stderr, "Writable output leaf was not rejected\n");
        ++failures;
    }
    for (open_failure = 1; open_failure <= 2; ++open_failure)
    {
        eReturnValues expected = open_failure == 1 ? FILE_OPEN_ERROR : INSECURE_PATH;
        for (int smart = 0; smart < 2; ++smart)
        {
            open_calls = 0;
            eReturnValues result = get_ATA_Log(&device, 0x11, "ATA_TEST", "bin", smart == 0, smart != 0, false,
                                               NULL, 0, ata, 512, 0);
            if (result != expected || open_calls != 1)
            {
                fprintf(stderr, "ATA open failure: smart=%d case=%d result=%d calls=%u\n", smart, open_failure,
                        result, open_calls);
                ++failures;
            }
        }
        open_calls = 0;
        eReturnValues result = pull_FARM_LogPage(&device, ata, 512, 0, 0, 0xa6, PULL_LOG_BIN_FILE_MODE,
                                                NAMING_SERIAL_NUMBER_DATE_TIME);
        if (result != expected || open_calls != 1)
        {
            fprintf(stderr, "FARM open failure: case=%d result=%d calls=%u\n", open_failure, result, open_calls);
            ++failures;
        }
        open_calls = 0;
        result = get_SCSI_Log(&device, 0x0d, 0, "SCSI_TEST", "bin", false, NULL, 0, scsi);
        if (result != (open_failure == 1 ? FAILURE : INSECURE_PATH) || open_calls != 1)
        {
            fprintf(stderr, "SCSI open failure: case=%d result=%d calls=%u\n", open_failure, result, open_calls);
            ++failures;
        }
    }
    open_failure = 0;
    json_result =
        create_And_Open_Secure_Log_File("config", 6, &json, NAMING_BYUSER, ata, strlen(ata), NULL, 0, "json", 4);
    if (json_result != INSECURE_PATH || json == NULL || json->file != NULL)
    {
        fprintf(stderr, "Generic JSON output unexpectedly used binary log acceptance\n");
        ++failures;
    }
    if (json != NULL && json->file != NULL)
    {
        if (secure_Close_File(json) != SEC_FILE_SUCCESS)
        {
            fprintf(stderr, "Cannot close unexpected JSON output\n");
            ++failures;
        }
        int directory = open(ata, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0 || unlinkat(directory, "config.json", 0) != 0)
        {
            perror("remove unexpected JSON output");
            ++failures;
        }
        if (directory >= 0 && close(directory) != 0)
        {
            perror("close ATA fixture");
            ++failures;
        }
    }
    free_Secure_File_Info(&json);

cleanup:
    if (have_bad && rmdir(bad) != 0)
    {
        perror("remove insecure fixture");
        ++failures;
    }
    if (have_scsi && rmdir(scsi) != 0)
    {
        perror("remove SCSI fixture");
        ++failures;
    }
    if (have_ata && rmdir(ata) != 0)
    {
        perror("remove ATA fixture");
        ++failures;
    }
    if (rmdir(root) != 0)
    {
        perror("remove test directory");
        ++failures;
    }
    return failures != 0;
}

#else
int main(void)
{
    fprintf(stderr, "SKIP: binary device-log API is unavailable\n");
    return 77;
}
#endif
