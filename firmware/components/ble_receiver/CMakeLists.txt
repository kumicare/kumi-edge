# Apps without NimBLE also see this component. For them it has no sources.
if(CONFIG_BT_NIMBLE_ENABLED)
    set(srcs "ble_receiver.cpp")
endif()
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    REQUIRES observation freertos
    PRIV_REQUIRES bt esp_timer
)
