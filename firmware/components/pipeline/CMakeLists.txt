idf_component_register(
    SRCS "pipeline.cpp"
    INCLUDE_DIRS "include"
    REQUIRES connectivity device door_decoder observation outbox publisher settings
)
