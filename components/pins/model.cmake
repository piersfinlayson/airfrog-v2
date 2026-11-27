# The Airfrog model this build is for, AF_MODEL_KEY, its key in
# airfrog-site's schema.toml, which the build passes with -DAF_MODEL_KEY.
# SITE is airfrog-site (default: beside this repository). Fails when the
# model's chip isn't IDF_TARGET. Sets AF_MODEL, the model's number,
# AF_MODEL_NAME, AF_MODEL_CONSTANT and AF_MODEL_RELEASED, and adds
# AF_MODEL, AF_MODEL_NAME and AF_MODEL_<constant> to every component's
# compile definitions. The bootloader is built with -DAF_MODEL_CONSTANT, the
# constant of AF_MODEL_<constant>.
# The app's sdkconfig.model.<key>, when there is one, is added to
# SDKCONFIG_DEFAULTS and is the build property AF_MODEL_DEFAULTS. An app
# includes this after project.cmake, before project().
#
# For tests of the test models (airfrog-site's tests/fixtures/models.toml),
# which don't have a pin table or an sdkconfig.model file:
# - -DAF_MODEL_TEST=ON reads the test models too (ci/schema.py --test)
# - -DAF_MODEL_PINS=KEY builds with the pin table and sdkconfig.model file
#   of the model with key KEY, on the same ESP-IDF target
if(NOT AF_MODEL_KEY)
    message(FATAL_ERROR "Build with -DAF_MODEL_KEY=KEY, a model's key in airfrog-site's schema.toml.")
endif()
if(DEFINED ENV{SITE})
    set(AF_SITE "$ENV{SITE}")
else()
    get_filename_component(AF_SITE "${CMAKE_CURRENT_LIST_DIR}/../../../airfrog-site" ABSOLUTE)
endif()
idf_build_get_property(af_python PYTHON)
if(AF_MODEL_TEST)
    set(af_schema "${af_python}" "${AF_SITE}/ci/schema.py" --test)
else()
    set(af_schema "${af_python}" "${AF_SITE}/ci/schema.py")
endif()
execute_process(
    COMMAND ${af_schema} model "${AF_MODEL_KEY}"
    OUTPUT_VARIABLE af_model
    RESULT_VARIABLE af_result)
if(NOT af_result EQUAL 0)
    message(FATAL_ERROR "${AF_SITE}/ci/schema.py model ${AF_MODEL_KEY} failed. Set SITE to airfrog-site.")
endif()
string(JSON AF_MODEL GET "${af_model}" value)
string(JSON AF_MODEL_NAME GET "${af_model}" name)
string(JSON AF_MODEL_CONSTANT GET "${af_model}" constant)
string(JSON AF_MODEL_RELEASED GET "${af_model}" released)
string(JSON af_target GET "${af_model}" target)
if(NOT af_target STREQUAL IDF_TARGET)
    message(FATAL_ERROR "Model ${AF_MODEL_KEY} is built for ${af_target}, not ${IDF_TARGET}.")
endif()
idf_build_set_property(COMPILE_DEFINITIONS "AF_MODEL=${AF_MODEL}u" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "AF_MODEL_NAME=\"${AF_MODEL_NAME}\"" APPEND)
set(af_pins_key "${AF_MODEL_KEY}")
set(af_pins_constant "${AF_MODEL_CONSTANT}")
if(AF_MODEL_PINS)
    execute_process(
        COMMAND ${af_schema} model "${AF_MODEL_PINS}"
        OUTPUT_VARIABLE af_pins
        RESULT_VARIABLE af_result)
    if(NOT af_result EQUAL 0)
        message(FATAL_ERROR "${AF_SITE}/ci/schema.py model ${AF_MODEL_PINS} failed.")
    endif()
    string(JSON af_pins_target GET "${af_pins}" target)
    if(NOT af_pins_target STREQUAL af_target)
        message(FATAL_ERROR "Model ${AF_MODEL_PINS} is built for ${af_pins_target}, not ${af_target}.")
    endif()
    set(af_pins_key "${AF_MODEL_PINS}")
    string(JSON af_pins_constant GET "${af_pins}" constant)
endif()
idf_build_set_property(COMPILE_DEFINITIONS "AF_MODEL_${af_pins_constant}" APPEND)
idf_build_set_property(EXTRA_CMAKE_ARGS "-DAF_MODEL_CONSTANT=${af_pins_constant}" APPEND)
set(af_defaults "${CMAKE_SOURCE_DIR}/sdkconfig.model.${af_pins_key}")
if(EXISTS "${af_defaults}")
    list(APPEND SDKCONFIG_DEFAULTS "${af_defaults}")
    idf_build_set_property(AF_MODEL_DEFAULTS "${af_defaults}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AF_SITE}/schema.toml")
