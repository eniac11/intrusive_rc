cmake_minimum_required(VERSION 4.1)
project(intrusive_rc VERSION 0.1.0)

include(CTest)
find_package(GTest)

#set(CMAKE_CXX_FLAGS "-g -O2 -w -fprofile-arcs -ftest-coverage")
#set(CMAKE_C_FLAGS "-g -O2 -w -fprofile-arcs -ftest-coverage")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS  OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
cmake_policy(SET CMP0155 OLD)
unset(CMAKE_CXX_SCANDEP_SOURCE)
unset(CMAKE_CXX_MODULE_MAP_FORMAT)
unset(CMAKE_CXX_MODULE_MAP_FLAG)
unset(CMAKE_CXX_MODULE_BMI_ONLY_FLAG)
set_property(SOURCE include/rc/rc.h PROPERTY LANGUAGE CXX)
add_library(intrusive_rc INTERFACE)
target_sources(intrusive_rc
        PUBLIC
        FILE_SET public_headers
        TYPE HEADERS
        BASE_DIRS include/rc
        FILES
        include/rc/rc.h
)

if (BUILD_TESTING)
    include(GoogleTest)

    #set(SANITISE_TESTS -fsanitize=address)

    add_executable(gtest_tests tests/suite.cpp tests/thread_suite.cpp tests/instantite_backoff.cpp)
    target_link_options(gtest_tests PRIVATE ${SANITISE_TESTS})
    target_compile_options(gtest_tests PRIVATE ${SANITISE_TESTS})
    target_link_libraries(gtest_tests PRIVATE GTest::gtest_main intrusive_rc)


    gtest_discover_tests(gtest_tests)
endif(BUILD_TESTING)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/intrusive_rc-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/intrusive_rc-config.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/intrusive_rc/intrusive_rc-config.cmake
)
write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/intrusive_rc-config-version.cmake
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMajorVersion
        ARCH_INDEPENDENT
)
install(TARGETS intrusive_rc EXPORT intrusive_rc-targets
        FILE_SET public_headers DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/intrusive_rc
)
install(
        EXPORT intrusive_rc-targets
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/intrusive_rc
        NAMESPACE intrusive_rc::
)
install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/intrusive_rc-config-version.cmake
        ${CMAKE_INSTALL_LIBDIR}/cmake/intrusive_rc/intrusive_rc-config.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/intrusive_rc
)