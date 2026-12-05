#!/bin/bash

ROOT_PWD=$(cd "$(dirname $0)" && cd -P "$(dirname "$SOURCE")" && pwd)


mkdir ${ROOT_PWD}/build
cd ${ROOT_PWD}/build
cmake .. 
make install -j 