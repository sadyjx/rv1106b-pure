//
// Created by ThinkPad on 2021-06-09.
//
#include "deviceUtils.h"
#include "FileUtil.h"
#include "log.h"
#include <string>

#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

using namespace std;
string trimstr(string s)
{
    size_t n = s.find_last_not_of(" \r\n\t");
    if (n != string::npos) {
        s.erase(n + 1, s.size() - n);
    }
    n = s.find_first_not_of(" \r\n\t");
    if (n != string::npos) {
        s.erase(0, n);
    }
    return s;
}
string deviceUtils::getId()
{
    return FileUtil::get("/sys/class/net/wlan0/address");
}

string deviceUtils::getIp()
{
    int          fd = -1;
    struct ifreq ifr;
    char         macAddress[18];

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return "";
    }

    strcpy(ifr.ifr_name, "wlan0");

    if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) {
        close(fd);
        return "";
    }

    struct sockaddr_in* addr = (struct sockaddr_in*)&ifr.ifr_addr;
    char                ip_str[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &(addr->sin_addr), ip_str, INET_ADDRSTRLEN);
    close(fd);
    return string(ip_str);
}

string deviceUtils::getMac()
{
    int          fd = -1;
    char         ifname[IFNAMSIZ];
    struct ifreq ifr;
    char         macAddress[18];

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return NULL;
    }

    strcpy(ifname, "wlan0");
    strcpy(ifr.ifr_name, ifname);

    if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) {
        close(fd);
        return NULL;
    }

    snprintf(macAddress, sizeof(macAddress), "%02x:%02x:%02x:%02x:%02x:%02x",
                (unsigned char)ifr.ifr_hwaddr.sa_data[0], (unsigned char)ifr.ifr_hwaddr.sa_data[1],
                (unsigned char)ifr.ifr_hwaddr.sa_data[2], (unsigned char)ifr.ifr_hwaddr.sa_data[3],
                (unsigned char)ifr.ifr_hwaddr.sa_data[4], (unsigned char)ifr.ifr_hwaddr.sa_data[5]);

    close(fd);

    std::string result(macAddress, macAddress + sizeof(macAddress));
    return {result.begin(), ::std::remove(result.begin(), result.end(), ':')};
}