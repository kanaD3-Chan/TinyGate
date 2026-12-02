#include "tg_sdcard.h"
#include "fake_sdk.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

enum { DEVICE = 42, DRIVE = 1 };
static const char drive_path[] = "1:";
static bool bus, device, vfs, diskio, fatfs, foreign_path;
static FATFS fs, other_fs;
static sdmmc_card_t *attached_card;
static int sectors, sector_size;
static esp_err_t errors[256];
static FRESULT mount_result, unmount_result;
static char trace[64];
static size_t trace_len;

static esp_err_t step(unsigned char code)
{
    assert(trace_len + 1 < sizeof(trace));
    trace[trace_len++] = code;
    trace[trace_len] = '\0';
    esp_err_t error = errors[code];
    errors[code] = ESP_OK;
    return error;
}

static void expect_trace(const char *expected)
{
    if (strcmp(trace, expected) != 0) fprintf(stderr, "expected %s, got %s\n", expected, trace);
    assert(strcmp(trace, expected) == 0);
    trace_len = 0;
    trace[0] = '\0';
}

void test_log(const char *tag, const char *message, ...)
{
    assert(tag && message);
}

const char *esp_err_to_name(esp_err_t error)
{
    assert(error != ESP_OK);
    return "injected error";
}

esp_err_t spi_bus_initialize(int host, const spi_bus_config_t *config, int dma)
{
    assert(host == SPI2_HOST && dma == SPI_DMA_CH_AUTO && !bus);
    assert(config->mosi_io_num == GPIO_NUM_2 && config->miso_io_num == GPIO_NUM_3);
    assert(config->sclk_io_num == GPIO_NUM_1 && config->max_transfer_sz == 4096);
    esp_err_t error = step('B');
    if (error == ESP_OK) bus = true;
    return error;
}

esp_err_t spi_bus_free(int host)
{
    assert(host == SPI2_HOST && bus && !device && !diskio);
    esp_err_t error = step('b');
    if (error == ESP_OK) bus = false;
    return error;
}

esp_err_t sdspi_host_init(void)
{
    assert(bus && !device);
    return step('H');
}

esp_err_t sdspi_host_init_device(const sdspi_device_config_t *config, sdspi_dev_handle_t *handle)
{
    assert(config->host_id == SPI2_HOST && config->gpio_cs == GPIO_NUM_0 && bus && !device);
    esp_err_t error = step('D');
    if (error == ESP_OK) {
        device = true;
        *handle = DEVICE;
    }
    return error;
}

esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t handle)
{
    assert(handle == DEVICE && device && bus && !diskio && !vfs && !fatfs);
    esp_err_t error = step('d');
    if (error == ESP_OK) {
        device = false;
        attached_card = NULL;
    }
    return error;
}

esp_err_t sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *card)
{
    assert(host->slot == DEVICE && host->max_freq_khz == 4000 && device);
    attached_card = card;  // Probe can leave a partially populated descriptor on error.
    *card = (sdmmc_card_t){ .csd = { sectors, sector_size }, .real_freq_khz = 3990 };
    return step('C');
}

esp_err_t ff_diskio_get_drive(BYTE *drive)
{
    assert(device && !diskio);
    esp_err_t error = step('P');
    if (error == ESP_OK) *drive = DRIVE;
    return error;
}

esp_err_t esp_vfs_fat_register(const esp_vfs_fat_conf_t *config, FATFS **out)
{
    assert(!vfs && !diskio && strcmp(config->base_path, "/sdcard") == 0);
    assert(strcmp(config->fat_drive, drive_path) == 0 && config->max_files == 4);
    esp_err_t error = step('V');
    if (foreign_path) {
        *out = &other_fs;
        return ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK) {
        vfs = true;
        *out = &fs;
    }
    return error;
}

esp_err_t esp_vfs_fat_unregister_path(const char *path)
{
    assert(strcmp(path, "/sdcard") == 0 && vfs && !fatfs && !foreign_path && diskio);
    vfs = false; // v6.1 destroys the context even when its lower-level unregister fails.
    return step('v');
}

void ff_diskio_register_sdmmc(BYTE drive, sdmmc_card_t *card)
{
    assert(drive == DRIVE && card == attached_card && device && vfs && !diskio);
    step('I');
    diskio = true;
}

void ff_diskio_unregister(BYTE drive)
{
    assert(drive == DRIVE && diskio && !vfs && !fatfs);
    step('i');
    diskio = false;
}

FRESULT f_mount(FATFS *mount, const char *drive, BYTE opt)
{
    assert(strcmp(drive, drive_path) == 0 && vfs && diskio);
    if (mount) {
        assert(mount == &fs && opt == 1 && !fatfs);
        step('F');
        // The FatFs volume can be visible even when the subsequent probe fails.
        fatfs = true;
        FRESULT result = mount_result;
        mount_result = FR_OK;
        return result;
    }
    assert(fatfs && opt == 0);
    step('f');
    FRESULT result = unmount_result;
    unmount_result = FR_OK;
    if (result == FR_OK) fatfs = false;
    return result;
}

static void expect_clean(void)
{
    assert(!bus && !device && !vfs && !diskio && !fatfs);
    assert(!tg_sdcard_is_mounted());
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("");
}

static void test_init_errors(void)
{
    static const struct {
        unsigned char stage;
        esp_err_t error;
        const char *trace;
    } cases[] = {
        { 'B', ESP_ERR_INVALID_STATE, "B" },
        { 'H', ESP_FAIL, "BHb" },
        { 'D', ESP_ERR_NO_MEM, "BHDb" },
        { 'C', ESP_ERR_TIMEOUT, "BHDCdb" }, // Empty slot.
        { 'C', ESP_FAIL, "BHDCdb" },        // Probe aborts after attaching the device.
        { 'P', ESP_ERR_NOT_FOUND, "BHDCPdb" },
        { 'V', ESP_ERR_NO_MEM, "BHDCPVdb" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        errors[cases[i].stage] = cases[i].error;
        assert(tg_sdcard_init() == cases[i].error);
        expect_trace(cases[i].trace);
        expect_clean();
    }

    foreign_path = true;
    assert(tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    expect_trace("BHDCPVdb");
    expect_clean();
    foreign_path = false;

    mount_result = FR_NO_FILESYSTEM;
    assert(tg_sdcard_init() == ESP_ERR_NOT_SUPPORTED);
    expect_trace("BHDCPVIFfvidb");
    expect_clean();

    mount_result = FR_DISK_ERR;
    unmount_result = FR_INVALID_DRIVE;
    assert(tg_sdcard_init() == ESP_FAIL);
    expect_trace("BHDCPVIFf");
    assert(!tg_sdcard_is_mounted() && tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("fvidb");
    expect_clean();

    mount_result = FR_NO_FILESYSTEM;
    errors['v'] = ESP_ERR_INVALID_STATE;
    errors['d'] = ESP_ERR_INVALID_STATE;
    assert(tg_sdcard_init() == ESP_ERR_NOT_SUPPORTED);
    expect_trace("BHDCPVIFfvid");
    assert(tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("db");
    expect_clean();

    foreign_path = true;
    errors['b'] = ESP_ERR_INVALID_STATE;
    assert(tg_sdcard_init() == ESP_FAIL);
    expect_trace("BHDCPVdb");
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("b");
    expect_clean();
    foreign_path = false;
}

static void start_mount(void)
{
    assert(tg_sdcard_init() == ESP_OK);
    assert(tg_sdcard_is_mounted());
    assert(tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    expect_trace("BHDCPVIF");
}

static void test_release_retries(void)
{
    start_mount();
    errors['v'] = ESP_ERR_INVALID_STATE;
    assert(tg_sdcard_deinit() == ESP_FAIL);
    expect_trace("fvidb");
    expect_clean();

    start_mount();
    unmount_result = FR_INVALID_DRIVE;
    assert(tg_sdcard_deinit() == ESP_FAIL);
    assert(tg_sdcard_is_mounted());
    expect_trace("f");
    errors['v'] = ESP_ERR_INVALID_STATE;
    errors['d'] = ESP_ERR_INVALID_STATE;
    assert(tg_sdcard_deinit() == ESP_FAIL);
    assert(!tg_sdcard_is_mounted());
    expect_trace("fvid");
    assert(tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    errors['b'] = ESP_ERR_INVALID_STATE;
    assert(tg_sdcard_deinit() == ESP_FAIL);
    expect_trace("db");
    assert(tg_sdcard_init() == ESP_ERR_INVALID_STATE);
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("b");
    expect_clean();
}

static void test_capacity(void)
{
    tg_sdcard_info_t info;
    assert(tg_sdcard_get_info(NULL) == ESP_ERR_INVALID_ARG);
    assert(tg_sdcard_get_info(&info) == ESP_ERR_INVALID_STATE);
    static const int invalid[][2] = {
        { 0, 512 }, { -1, 512 }, { 1, -1 }, { 1, 0 }, { 1, 768 }, { 1, 8192 },
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        sectors = invalid[i][0];
        sector_size = invalid[i][1];
        assert(tg_sdcard_init() == ESP_ERR_INVALID_SIZE);
        expect_trace("BHDCdb");
        expect_clean();
    }
    sectors = INT_MAX;
    sector_size = 512;
    start_mount();
    assert(tg_sdcard_get_info(&info) == ESP_OK);
    assert(info.capacity_bytes == UINT64_C(1099511627264));
    assert(info.sector_size_bytes == 512 && info.clock_khz == 3990);
    assert(tg_sdcard_deinit() == ESP_OK);
    expect_trace("fvidb");
    expect_clean();
}

int main(void)
{
    sectors = 100000;
    sector_size = 512;
    test_init_errors();
    test_release_retries();
    test_capacity();
    puts("tg_sdcard host tests passed");
    return 0;
}
