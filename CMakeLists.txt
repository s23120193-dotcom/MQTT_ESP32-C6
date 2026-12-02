cmake_minimum_required(VERSION 3.22)

# Requerido por la práctica: componente protocol_examples_common para conexión Wi-Fi rápida
set(EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(mqtt_integrado_freertos)
