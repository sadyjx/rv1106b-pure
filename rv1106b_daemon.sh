#!/bin/sh
OTA_VER=1.0.14

echo "daemon started" > /dev/kmsg

SCRIPT_NAME=$(basename "$0")

sleep 5
echo "insmod rknpu.ko" > /dev/kmsg
insmod /oem/usr/ko/rknpu.ko
echo "rv1106b daemon started" > /dev/kmsg

while true; do    
    ps | grep rv1106b_rtsp_yolov5 | grep -v grep | grep -v $SCRIPT_NAME | grep -v defunct > /dev/null
    if [ "$?" -eq "1" ]; then
        if [ -e /tmp/rv1106b_rtsp_yolov5  ]; then
            echo "move rv1106b_rtsp_yolov5 to /userdata/" > /dev/kmsg
            cp /userdata/rv1106b_rtsp_yolov5 /userdata/rv1106b_rtsp_yolov5.bak
            sync
            mv /tmp/rv1106b_rtsp_yolov5 /userdata/
            sync
        fi
        if [ -e /tmp/yolov5081.rknn  ]; then
            echo "move yolov5081.rknn to /userdata/" > /dev/kmsg
            cp /userdata/yolov5081.rknn /userdata/yolov5081.rknn.bak
            sync
            mv /tmp/yolov5081.rknn /userdata/
            sync
        fi
        if [ ! -e /userdata/rv1106b_rtsp_yolov5  ]; then
            echo "no rv1106b_rtsp_yolov5 found, restore backup" > /dev/kmsg
            cp /userdata/rv1106b_rtsp_yolov5.bak /userdata/rv1106b_rtsp_yolov5
            sync
        fi 
        if [ ! -e /userdata/yolov5081.rknn  ]; then
            echo "no yolov5081.rknn found, restore backup" > /dev/kmsg
            cp /userdata/yolov5081.rknn.bak /userdata/yolov5081.rknn
            sync
        fi
        echo "start rv1106b_rtsp_yolov5" > /dev/kmsg
        export LD_LIBRARY_PATH=/lib:/usr/lib:/userdata:/oem/usr/lib
        chmod +x /userdata/nmap
        chmod +x /userdata/rv1106b_rtsp_yolov5
        # /userdata/rv1106b_rtsp_yolov5 > /userdata/log &
        # /userdata/rv1106b_rtsp_yolov5 > /dev/null &
        /userdata/rv1106b_rtsp_yolov5 &
    fi
    sleep 1
done
