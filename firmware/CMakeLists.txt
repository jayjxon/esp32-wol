cmake_minimum_required(VERSION 3.16)

# Optional, git-ignored credentials (copy sdkconfig.credentials.example).
# Like all sdkconfig defaults they only apply when sdkconfig is (re)created:
# delete sdkconfig or run `idf.py fullclean` after editing.
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.credentials")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.credentials")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wol_broker)
