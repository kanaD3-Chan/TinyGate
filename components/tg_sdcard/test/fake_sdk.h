#pragma once

#include <stdint.h>
#include <stddef.h>

typedef int esp_err_t;
enum {
    ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_SIZE,
    ESP_ERR_NOT_SUPPORTED, ESP_ERR_NOT_FOUND, ESP_ERR_NO_MEM, ESP_ERR_TIMEOUT,
};
void test_log(const char *tag, const char *message, ...);
#define ESP_LOGE test_log
const char *esp_err_to_name(esp_err_t error);

enum { SPI2_HOST = 1, SPI_DMA_CH_AUTO = 3 };
enum { GPIO_NUM_0, GPIO_NUM_1, GPIO_NUM_2, GPIO_NUM_3 };
typedef struct {
    int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz;
} spi_bus_config_t;
esp_err_t spi_bus_initialize(int host, const spi_bus_config_t *bus, int dma);
esp_err_t spi_bus_free(int host);

typedef int sdspi_dev_handle_t;
typedef struct { int host_id, gpio_cs; } sdspi_device_config_t;
#define SDSPI_DEVICE_CONFIG_DEFAULT() {0}
esp_err_t sdspi_host_init(void);
esp_err_t sdspi_host_init_device(const sdspi_device_config_t *device, sdspi_dev_handle_t *handle);
esp_err_t sdspi_host_remove_device(sdspi_dev_handle_t device);

typedef struct { int slot, max_freq_khz; } sdmmc_host_t;
#define SDSPI_HOST_DEFAULT() {0}
typedef struct {
    struct { int capacity, sector_size; } csd;
    int real_freq_khz;
} sdmmc_card_t;
esp_err_t sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *card);

typedef uint8_t BYTE;
typedef struct { int unused; } FATFS;
typedef enum { FR_OK, FR_DISK_ERR, FR_INT_ERR, FR_INVALID_DRIVE, FR_NO_FILESYSTEM } FRESULT;
#define FF_MIN_SS 512
#define FF_MAX_SS 4096
typedef struct { const char *base_path, *fat_drive; size_t max_files; } esp_vfs_fat_conf_t;
esp_err_t esp_vfs_fat_register(const esp_vfs_fat_conf_t *config, FATFS **fs);
esp_err_t esp_vfs_fat_unregister_path(const char *path);
esp_err_t ff_diskio_get_drive(BYTE *drive);
void ff_diskio_register_sdmmc(BYTE drive, sdmmc_card_t *card);
void ff_diskio_unregister(BYTE drive);
FRESULT f_mount(FATFS *fs, const char *drive, BYTE opt);
