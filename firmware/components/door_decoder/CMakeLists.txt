idf_component_register(
    SRCS "door_decoder.cpp" "psa_aes_ccm.cpp"
    INCLUDE_DIRS "include"
    REQUIRES mbedtls
)
