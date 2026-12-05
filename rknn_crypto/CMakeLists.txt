cmake_minimum_required(VERSION 3.22)	

# project(rknn_crypto)

include_directories(.)

file(GLOB_RECURSE crypto_utils utils/*.cpp)
file(GLOB_RECURSE crypto_license license/*.cpp)

include_directories(license)
include_directories(utils)

add_library(rknn_crypto ${crypto_utils} ${crypto_license})
target_include_directories(rknn_crypto PRIVATE ../include)
target_link_libraries(rknn_crypto pthread ${SSL_LIB} ${CRYPTO_LIB})
