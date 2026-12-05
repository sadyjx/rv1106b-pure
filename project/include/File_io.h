#ifndef __FILE_IO_H_
#define __FILE_IO_H_

#ifndef MAC
#define DEV_MAC 1
#define DEV_IP  2
#define IN_COUNT 3
#define OUT_COUNT 4
#define OTA_VER 5
#define APP_VER 6
#define STATUS  7
#define RECT_X  8
#define RECT_Y  9
#define RECT_W  10
#define RECT_H  11
#define ClIENT_IP 12
#endif

#include "json.hpp"

struct Rect
{
    uint x, y, w, h;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(Rect, x, y, w, h);
};
// #include "msg_proto.hpp"
//extern char mqtt_file[] = "./model/mqtt_transfer_data.txt";
/** * Rect 结构体
 * 描述设备的“拌线框”区域，用于视频分析或边界检测。 */
// typedef struct {
//     int x;      // 拌线框左上角的 X 坐标（单位：像素）
//     int y;      // 拌线框左上角的 Y 坐标（单位：像素）
//     int w;      // 拌线框的宽度（单位：像素）
//     int h;      // 拌线框的高度（单位：像素）
// } Rect;

/** * DeviceInfo 结构体
 * 描述设备的基本信息与状态，用于构建 MQTT 消息中的 body 部分。 */
typedef struct {
    char mac[18];        // 设备 MAC 地址（格式如 "E4:34:AF:33:44:FE"）
    char ip[16];         // 设备当前的 IP 地址（格式如 "192.168.1.100"）
    
    char in_count[32];        // 进入人数（整型，发送时转为字符串）
    char out_count[32];       // 离开人数（整型，发送时转为字符串）
    
    char ota_ver[32];    // 固件版本号（字符串，如 "20230328"）
    char app_ver[16];    // 应用程序版本号（字符串，如 "1.2"）
    
    int status;          // 设备状态：
                         //   1 - 默认运行状态
                         //   2 - 升级中，正在下载文件
                         //   3 - 升级中，文件已下载完成，等待执行升级
    Rect rect;           // 拌线框区域信息（见 Rect 结构体说明）
    char client_ip[16];   //  save clinet ip
} DeviceInfo;

extern int file_io(const char *file_path, int mode, int line_number, char *data);
extern void int_to_str(int num, char *buffer, size_t size);
extern int str_to_int(const char *str);
extern int info_init(const char *file_path);

extern void debug_print_device_info(void);
#endif