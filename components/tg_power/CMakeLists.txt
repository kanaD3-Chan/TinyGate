set(TG_POWER_ADC_GPIO "$ENV{TG_POWER_ADC_GPIO}" CACHE STRING
    "Verified free ADC-capable GPIO on a board revision with VCAP sensing.")
set(TG_POWER_DIVIDER_RATIO "$ENV{TG_POWER_DIVIDER_RATIO}" CACHE STRING
    "Verified VCAP to ADC input voltage ratio.")

set(power_private_requires esp_hal_gpio)
if(NOT TG_POWER_ADC_GPIO STREQUAL "" OR NOT TG_POWER_DIVIDER_RATIO STREQUAL "")
    if(TG_POWER_ADC_GPIO STREQUAL "" OR TG_POWER_DIVIDER_RATIO STREQUAL "")
        message(FATAL_ERROR "Configure both TG_POWER_ADC_GPIO and TG_POWER_DIVIDER_RATIO to enable VCAP sampling")
    endif()
    if(NOT TG_POWER_ADC_GPIO MATCHES "^[0-6]$")
        message(FATAL_ERROR "TG_POWER_ADC_GPIO must be a verified free ESP32-C6 ADC pin (GPIO0–GPIO6)")
    endif()
    if(NOT TG_POWER_DIVIDER_RATIO MATCHES "^[0-9]+([.][0-9]+)?$"
       OR TG_POWER_DIVIDER_RATIO LESS 1.666667)
        message(FATAL_ERROR "TG_POWER_DIVIDER_RATIO must scale 5.5 V below the ADC input range")
    endif()
    list(APPEND power_private_requires esp_adc)
endif()

idf_component_register(
    SRCS "src/tg_power.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_driver_gpio esp_hw_support freertos log
    PRIV_REQUIRES ${power_private_requires}
)

if(NOT TG_POWER_ADC_GPIO STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        TG_POWER_ADC_GPIO=${TG_POWER_ADC_GPIO}
        TG_POWER_DIVIDER_RATIO=${TG_POWER_DIVIDER_RATIO})
endif()
