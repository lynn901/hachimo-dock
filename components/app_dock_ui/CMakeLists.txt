idf_component_register(SRCS "app_dock_ui.c" "pet_frames_data.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-gsp)
include("${MOSAICO_UTILS_ROOT}/mosaico-tools/cmake/gsp_bundle.cmake")
mosaico_gsp_add_ui_bundle(${COMPONENT_LIB} "ui/main.json")
