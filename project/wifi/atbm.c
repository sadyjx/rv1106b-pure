
#include <arpa/inet.h>
#include <asm/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdint.h>

#include "atbm_ioctl_ext.h"
#include "atbm_tool.h"

void MAC_printf(unsigned char mac[6])
{
    printf("%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}
void setup_network(const char* ip, const char* netmask, const char* gw, const char* iface)
{
    char cmd[256];

    // 配置 IP + 子网掩码
    snprintf(cmd, sizeof(cmd), "ifconfig %s %s netmask %s up", iface, ip, netmask);
    system(cmd);

    printf("%s\n", cmd);

    // 添加默认网关
    snprintf(cmd, sizeof(cmd), "route add default gw %s dev %s", gw, iface);
    int ret = system(cmd);
    if (ret != 0) {
        printf("Failed to add default route! Check if gw %s is in the same subnet as %s/%s\n", gw, ip, netmask);
    }
    printf("%s\n", cmd);

    // DNS
    system("echo nameserver 114.114.114.114 > /etc/resolv.conf");

    printf("Network configured: IP=%s, Mask=%s, GW=%s, IFACE=%s\n", ip, netmask, gw, iface);
}

static int _open_dev(void) { return open("/dev/atbm_ioctl", O_RDWR); }

int print_wifi_version(void)
{
    int fd = _open_dev();
    if (fd < 0) {
        printf("[WIFI VERSION] open /dev/atbm_ioctl failed: %s\n", strerror(errno));
        return -1;
    }

    /* ATBM_SDK_VERSION 期望 struct version_info (132B), 传小缓冲区会被驱动写溢出导致段错误 */
    struct version_info info;
    memset(&info, 0, sizeof(info));

    int ret = -1;
    if (ioctl(fd, ATBM_SDK_VERSION, &info) == 0) {
        char  *sdk  = (char *)info.sdk_ver;
        size_t len  = strnlen(sdk, sizeof(info.sdk_ver));
        while (len > 0 && (sdk[len - 1] == '\n' || sdk[len - 1] == '\r'))
            sdk[--len] = '\0';
        printf("[WIFI VERSION] firmware 0x%08x, sdk %s\n", info.status, sdk);
        ret = 0;
    }
    else
        printf("[WIFI VERSION] ioctl ATBM_SDK_VERSION failed: %s\n", strerror(errno));

    close(fd);
    return ret;
}

int clear_wifi_config(void)
{
    int fd = _open_dev();
    if (fd < 0) {
        printf("open atbm device to clear wifi config failed: %s\n", strerror(errno));
        return 0;
    }

    int ret = ioctl(fd, ATBM_CLEAR_WIFI_CFG);
    if (ret != 0)
        printf("clear saved wifi config failed: %s\n", strerror(errno));
    close(fd);
    return ret == 0;
}

int wifi_set_auto_reconn(int enable)
{
    int fd = _open_dev();
    if (fd < 0) {
        printf("open atbm device to set auto reconnect failed: %s\n", strerror(errno));
        return -1;
    }
    struct auto_reconnect_req req;
    memset(&req, 0, sizeof(req));
    req.auto_enable = enable ? 1 : 0;
    int ret = ioctl(fd, ATBM_AUTO_RECONN, &req);
    if (ret != 0)
        printf("set auto reconnect %d failed: %s\n", enable ? 1 : 0, strerror(errno));
    close(fd);
    return ret == 0 ? 0 : -1;
}

int start_check_alive_cmd(uint32_t period, uint32_t tmo_cnt)
{
    int fp = _open_dev();

    struct check_alive_req cmd;
    cmd.period  = period;
    cmd.tmo_cnt = tmo_cnt;

    if (ioctl(fp, ATBM_CHECK_ALIVE, &cmd)) {
        close(fp);
        return -1;
    }
    close(fp);
    return 0;
}

int rssi(void)
{
    int              fp = _open_dev();
    struct rssi_info rssi;

    if (ioctl(fp, ATBM_RSSI, &rssi)) {
        close(fp);
        return 0;
    }
    close(fp);
    return rssi.rssi;

    printf("current rssi: %d\n", rssi.rssi);
}
int is_wifi_sta_mode(void)
{
    struct status_info status_info;
    memset(&status_info, 0, sizeof(struct status_info));
    int fp = _open_dev();
    if (ioctl(fp, ATBM_STATUS, (unsigned long)(&status_info))) {
        close(fp);
        return -1;
    }
    close(fp);
    return status_info.wifimode == 0;
}
int is_wifi_connected(void)
{
    struct status_info status_info;
    memset(&status_info, 0, sizeof(struct status_info));
    int fp = _open_dev();
    if (ioctl(fp, ATBM_STATUS, (unsigned long)(&status_info))) {
        close(fp);
        return -1;
    }
    close(fp);
    return status_info.bconnect && status_info.con_event.ipaddr != 0;
}

// AP 已关联的 STA 数。失败返回 -1。不要用本机 IP / bconnect 代替。
int wifi_ap_sta_count(void)
{
    struct stalist_info list;
    memset(&list, 0, sizeof(list));
    int fd = _open_dev();
    if (fd < 0)
        return -1;
    if (ioctl(fd, ATBM_GET_STALIST, &list) != 0) {
        close(fd);
        return -1;
    }
    close(fd);
    if (list.sta_cnt > MAX_NUM_LINK_AP)
        return -1;
    return list.sta_cnt;
}

int mode_change(char is_ap)
{
    int fd = _open_dev();
    if (fd < 0) {
        return -1;
    }
    int ret = (0 == ioctl(fd, ATBM_WIFI_MODE, is_ap));
    close(fd);
    return ret;
}

int wifi_scan_find_best_ssid(const char* prefix, char* ssid, size_t ssid_size)
{
    if (!prefix || !ssid || ssid_size == 0)
        return -1;

    ssid[0] = '\0';
    size_t prefix_len = strlen(prefix);
    if (prefix_len == 0)
        return -1;

    int fd = _open_dev();
    if (fd < 0)
        return -1;

    if (ioctl(fd, ATBM_SCAN) != 0) {
        printf("wifi scan failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    // ATBM_SCAN starts an asynchronous scan. Give the driver enough time to collect results
    // before requesting ATBM_SCAN_INFO.
    usleep(3000000);

    struct scan_result result;
    memset(&result, 0, sizeof(result));
    if (ioctl(fd, ATBM_SCAN_INFO, (unsigned long)(&result)) != 0) {
        printf("wifi scan result failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);

    unsigned int scan_cnt = result.scan_cnt;
    if (scan_cnt > SCAN_RESULT_MAX_CNT)
        scan_cnt = SCAN_RESULT_MAX_CNT;

    int  best_rssi = -128;
    bool found     = false;
    for (unsigned int i = 0; i < scan_cnt; ++i) {
        const struct scan_result_info* info = &result.scan_info[i];
        size_t ssid_len = info->ssidlen;
        if (ssid_len > sizeof(info->ssid))
            ssid_len = sizeof(info->ssid);
        if (ssid_len < prefix_len || memcmp(info->ssid, prefix, prefix_len) != 0)
            continue;
        if (ssid_len >= ssid_size)
            continue;
        if (!found || info->rssi > best_rssi) {
            memcpy(ssid, info->ssid, ssid_len);
            ssid[ssid_len] = '\0';
            best_rssi      = info->rssi;
            found          = true;
        }
    }

    if (found)
        printf("wifi scan selected ssid %s rssi %d\n", ssid, best_rssi);
    else
        printf("wifi scan found no ssid with prefix %s\n", prefix);
    return found ? 1 : 0;
}

int ap_enable(const char* ssid, const char* pass)
{
    struct ap_cfg ap_cfg_set;
    memset(&ap_cfg_set, 0, sizeof(struct ap_cfg));
    ap_cfg_set.ap_parameter.ssidLength = strlen(ssid);
    strcpy(ap_cfg_set.ap_parameter.ssid, ssid);
    ap_cfg_set.ap_parameter.keyMgmt   = 4;
    ap_cfg_set.ap_parameter.keyLength = strlen(pass);
    strcpy(ap_cfg_set.ap_parameter.key, pass);
    int fd = _open_dev();
    if (fd < 0) {
        return -1;
    }
    int ret = (0 == ioctl(fd, ATBM_AP_CFG, (unsigned long)(&ap_cfg_set)));
    printf("ap ssid %s ssid-l %d pass %s pass-l %d ret %d\n", ap_cfg_set.ap_parameter.ssid,
           ap_cfg_set.ap_parameter.ssidLength, ap_cfg_set.ap_parameter.key, ap_cfg_set.ap_parameter.keyLength, ret);
    close(fd);
    return ret;
}

int sta_connect(const char* ssid, size_t ssid_len, const char* pass, size_t pass_len)
{
    struct connect_info connect_info_set;
    memset(&connect_info_set, 0, sizeof(struct connect_info));
    connect_info_set.ssidLength = ssid_len;
    memcpy(connect_info_set.ssid, ssid, ssid_len);
    connect_info_set.keyMgmt   = 4;
    connect_info_set.keyLength = pass_len;
    memcpy(connect_info_set.key, pass, pass_len);
    int fd = _open_dev();
    if (fd < 0) {
        return -1;
    }
    int ret = (0 == ioctl(fd, ATBM_CONNECT, (unsigned long)(&connect_info_set)));
    printf("sta_connect ssid %s ssid-l %d pass %s pass-l %d ret %d\n", connect_info_set.ssid,
           connect_info_set.ssidLength, connect_info_set.key, connect_info_set.keyLength, ret);
    close(fd);
    return ret;
}

int get_status_send(int fp)
{
    int                ret = 0;
    struct status_info status_info;
    struct in_addr     addr;
    struct in_addr     ipaddr;
    struct in_addr     gwaddr;
    struct in_addr     maskaddr;
    char               ip_str[32]   = {0};
    char               mask_str[32] = {0};
    char               gw_str[32]   = {0};

    memset(&status_info, 0, sizeof(struct status_info));
    ret = ioctl(fp, ATBM_STATUS, (unsigned long)(&status_info));
    if (ret) {
        goto err;
    }

    printf("mj wifi_mode=%s\n", status_info.wifimode ? "AP" : "STA");
    if (status_info.wifimode || status_info.bconnect && status_info.con_event.ipaddr != 0) {
        status_info.con_event.ssid[status_info.con_event.ssidlen] = 0;
        printf("wpa_state=ACTIVE\n");
        printf("ssid=%s\n", status_info.con_event.ssid);
        addr.s_addr   = status_info.con_event.ipaddr;
        ipaddr.s_addr = status_info.con_event.ipaddr;
        printf("ip_address=%s\n", inet_ntoa(addr));
        printf("mac_address=");
        if (status_info.wifimode) {
            MAC_printf(status_info.macaddr);
        }
        else {
            MAC_printf(status_info.con_event.bssid);
        }
        addr.s_addr     = status_info.con_event.ipmask;
        maskaddr.s_addr = status_info.con_event.ipmask;
        printf("\nip_mask=%s\n", inet_ntoa(maskaddr));
        addr.s_addr   = status_info.con_event.gwaddr;
        gwaddr.s_addr = status_info.con_event.gwaddr;
        printf("gate_way=%s\n", inet_ntoa(addr));

        printf("ip_address=%s\n", inet_ntoa(ipaddr));
        printf("gw_address=%s\n", inet_ntoa(gwaddr));

        snprintf(ip_str, sizeof(ip_str), "%s", inet_ntoa(ipaddr));
        snprintf(mask_str, sizeof(mask_str), "%s", inet_ntoa(maskaddr));
        snprintf(gw_str, sizeof(gw_str), "%s", inet_ntoa(gwaddr));
        printf("\nmj ip_mask=%s\n", mask_str);
        printf("mj ip_address=%s\n", ip_str);
        printf("mj gate_way=%s\n", gw_str);
        // 成功连接并获取 IP
        setup_network(ip_str, mask_str, gw_str, "wlan0");

        // setup_network(inet_ntoa(ipaddr), inet_ntoa(maskaddr), inet_ntoa(gwaddr), "wlan0");
        return 0;
    }
    else {
        printf("wpa_state=INACTIVE\n");
    }

    return 1;
err:
    return -1;
}
