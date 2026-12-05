#!/bin/bash
CURR_DIR=$(pwd)

SDK_PATH=/home/yjx/rv1106b/rv1106_1103-sdk
SDK_USERDATA_PATH=$SDK_PATH/media/samples/example/test/source
OUT_PATH=$SDK_PATH/output
IMG_PATH=$OUT_PATH/image

cp rv1106b_daemon.sh $SDK_USERDATA_PATH
cp build/rv1106b_rtsp_yolov5 $SDK_USERDATA_PATH
cp project/model/yolov5081.rknn $SDK_USERDATA_PATH
cp nmap/* $SDK_USERDATA_PATH
# 4ee8e80 起 app 动态链接 OpenSSL 1.1（libssl.so.1.1 / libcrypto.so.1.1，二者又依赖 libz.so.1）。老 SDK 的 rootfs 都没有，
# 放进 userdata（daemon 的 LD_LIBRARY_PATH 含 /userdata）。用 sdk_new rootfs 里 strip 过的同一份库。
SSL_LIB_DIR=/home/yjx/rv1106b/sdk_new/output/out/rootfs_uclibc_rv1103b/lib
cp $SSL_LIB_DIR/libssl.so.1.1 $SSL_LIB_DIR/libcrypto.so.1.1 $SSL_LIB_DIR/libz.so.1 $SDK_USERDATA_PATH || { echo "缺少 OpenSSL 1.1 库: $SSL_LIB_DIR"; exit 1; }
cd $SDK_PATH && ./build.sh || { echo "SDK build.sh 失败，不打包"; exit 1; }
cd $CURR_DIR

mv $IMG_PATH/userdata_2KB_128KB_44MB.ubi $IMG_PATH/userdata.img
rm $IMG_PATH/userdata_*
OUT_IMG_NAME="image-$(date +%Y%m%d).tar.gz"
tar zcvf $OUT_IMG_NAME -C $OUT_PATH image
