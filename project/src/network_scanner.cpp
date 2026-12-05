#include "network_scanner.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <iostream>
#include <map>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <opencv2/core/hal/interface.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "utils.hpp"

using namespace std;

// Debug log switch (default: false)
const bool DEBUG_ENABLED = false;
// const bool DEBUG_ENABLED = true;

// Debug log macro
#define DEBUG_LOG(msg)                                                                                                 \
    do {                                                                                                               \
        if (DEBUG_ENABLED)                                                                                             \
            cout << msg;                                                                                               \
    } while (0)
#define DEBUG_LOG_LINE(msg)                                                                                            \
    do {                                                                                                               \
        if (DEBUG_ENABLED)                                                                                             \
            cout << msg << endl;                                                                                       \
    } while (0)

// Helper function to extract port number and check if it's open
bool extract_port_info(const char* buffer, int& port)
{
    // Extract port number
    char* port_end = strchr(const_cast<char*>(buffer), '/');
    if (!port_end) {
        return false;
    }

    *port_end = '\0';
    port      = atoi(buffer);

    // Check if port is open
    char* state_start = port_end + 1;
    // Skip any whitespace
    while (*state_start == ' ' || *state_start == '\t') {
        state_start++;
    }
    // Skip "tcp" part
    if (strncmp(state_start, "tcp", 3) == 0) {
        state_start += 3;
        // Skip whitespace after tcp
        while (*state_start == ' ' || *state_start == '\t') {
            state_start++;
        }
    }
    // Check if state starts with "open"
    return (strncmp(state_start, "open", 4) == 0);
}

// Helper function to extract IP address from nmap scan report line
string extract_ip_from_report(const char* buffer)
{
    char* for_start = strstr(const_cast<char*>(buffer), "for");
    if (!for_start) {
        return "";
    }

    for_start += 3;  // Skip "for"
    // Skip whitespace
    while (*for_start == ' ' || *for_start == '\t') {
        for_start++;
    }

    // Find the end of the IP address
    char* ip_end = for_start;
    while (*ip_end != ' ' && *ip_end != '\n' && *ip_end != '\0') {
        ip_end++;
    }

    // Extract IP address
    if (ip_end > for_start) {
        char temp_ip[16];  // Max IPv4 address length
        strncpy(temp_ip, for_start, ip_end - for_start);
        temp_ip[ip_end - for_start] = '\0';
        return temp_ip;
    }

    return "";
}

// Helper function to extract MAC and vendor information
void extract_mac_vendor(const char* buffer, string& mac, string& vendor)
{
    char* mac_start = strstr(const_cast<char*>(buffer), "MAC Address:");
    if (!mac_start) {
        return;
    }

    mac_start += 13;  // Skip "MAC Address: "
    char* mac_end = strchr(mac_start, ' ');
    if (!mac_end) {
        return;
    }

    *mac_end = '\0';
    mac      = mac_start;

    // Extract Vendor
    char* vendor_start = strchr(mac_end + 1, '(');
    if (vendor_start) {
        vendor_start += 1;  // Skip "("
        char* vendor_end = strchr(vendor_start, ')');
        if (vendor_end) {
            *vendor_end = '\0';
            vendor      = vendor_start;
        }
    }
}

string get_wlan0_ip()
{
    struct ifaddrs *ifaddr, *ifa;
    int             family;
    char            host[NI_MAXHOST];

    if (getifaddrs(&ifaddr) == -1) {
        perror("getifaddrs");
        return "";
    }

    string wlan0_ip = "";
    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL) {
            continue;
        }

        family = ifa->ifa_addr->sa_family;
        if (strcmp(ifa->ifa_name, "wlan0") == 0 && family == AF_INET) {
            if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, NULL, 0, NI_NUMERICHOST)
                == 0) {
                wlan0_ip = host;
                break;
            }
        }
    }

    freeifaddrs(ifaddr);
    return wlan0_ip;
}

string get_network_segment(const string& ip)
{
    size_t last_dot = ip.rfind('.');
    if (last_dot == string::npos) {
        return "";
    }
    return ip.substr(0, last_dot + 1) + "0/24";
}

vector<string> scan_network(const string& network_segment, const string& nmap_path, int camera_scan_way)
{
    vector<string> live_hosts;
    char           command[512];

    // Extract nmap directory path
    string nmap_dir = nmap_path.substr(0, nmap_path.rfind('/'));

    if (camera_scan_way == 1) {
        snprintf(command, sizeof(command), "%s --datadir %s -sn -PE %s 2>&1", nmap_path.c_str(), nmap_dir.c_str(),
                 network_segment.c_str());
    } else {
        snprintf(command, sizeof(command), "%s --datadir %s -sn -PE --disable-arp-ping %s 2>&1", nmap_path.c_str(), nmap_dir.c_str(),
                 network_segment.c_str());
    }

    DEBUG_LOG_LINE("[DEBUG] Running command: " << command);
    // Read and parse output directly
    char   buffer[1024];
    string current_ip = "";
    bool   host_is_up = false;
    {
        std::lock_guard<std::mutex> lock(systime_mtx);
        FILE*                       pipe = popen(command, "r");
        if (!pipe) {
            cerr << "popen failed!" << endl;
            return live_hosts;
        }

        while (fgets(buffer, sizeof(buffer), pipe) != NULL) {
            DEBUG_LOG("[DEBUG] " << buffer);

            // Check if this line contains a new host
            if (strstr(buffer, "Nmap scan report for")) {
                // If we have a current IP and the host is up, add it to the list
                if (!current_ip.empty() && host_is_up) {
                    live_hosts.push_back(current_ip);
                    DEBUG_LOG_LINE("[DEBUG] Found live host: " << current_ip);
                }

                // Extract IP from the line
                current_ip = extract_ip_from_report(buffer);
                host_is_up = false;
            }

            // Check if this line indicates the host is up
            if (strstr(buffer, "Host is up")) {
                host_is_up = true;
            }
        }
        pclose(pipe);
        SystimeDelaySync();
    }

    // Add the last host if it's up
    if (!current_ip.empty() && host_is_up) {
        live_hosts.push_back(current_ip);
        DEBUG_LOG_LINE("[DEBUG] Found live host: " << current_ip);
    }

    DEBUG_LOG_LINE("[DEBUG] Total live hosts found: " << live_hosts.size());
    return live_hosts;
}

vector<Device> scan_ports(const vector<string>& live_hosts, const string& ports, const string& nmap_path)
{
    vector<Device> devices;

    if (live_hosts.empty()) {
        return devices;
    }

    // Build hosts string
    string hosts;
    for (size_t i = 0; i < live_hosts.size(); ++i) {
        hosts += live_hosts[i];
        if (i < live_hosts.size() - 1) {
            hosts += " ";
        }
    }

    // Extract nmap directory path
    string nmap_dir = nmap_path.substr(0, nmap_path.rfind('/'));

    char command[1024];
    snprintf(command, sizeof(command), "%s --datadir %s -sS -p %s %s 2>&1", nmap_path.c_str(), nmap_dir.c_str(),
             ports.c_str(), hosts.c_str());

    DEBUG_LOG_LINE("[DEBUG] Running command: " << command);
    // Read and parse output directly
    char   buffer[1024];
    Device current_device;
    bool   in_port_section = false;
    bool   device_started  = false;
    {
        std::lock_guard<std::mutex> lock(systime_mtx);
        FILE*                       pipe = popen(command, "r");
        if (!pipe) {
            cerr << "popen failed!" << endl;
            return devices;
        }

        while (fgets(buffer, sizeof(buffer), pipe) != NULL) {
            DEBUG_LOG("[DEBUG] " << buffer);

            // Check if this is a new host report
            if (strstr(buffer, "Nmap scan report for")) {
                // If we have a current device, add it to the list
                if (device_started && !current_device.ip.empty()) {
                    devices.push_back(current_device);
                }

                // Start a new device
                current_device  = Device();
                device_started  = true;
                in_port_section = false;

                // Extract name and IP
                char* name_start = buffer + strlen("Nmap scan report for");
                // Skip whitespace
                while (*name_start == ' ' || *name_start == '\t') {
                    name_start++;
                }

                char* ip_start = strstr(name_start, "(");
                if (ip_start) {
                    // Case 1: Format like "Nmap scan report for XiaoQiang (192.168.31.1)"
                    *ip_start           = '\0';
                    current_device.name = name_start;
                    // Clean up name
                    current_device.name.erase(current_device.name.find_last_not_of(" \n\t") + 1);

                    // Extract IP
                    ip_start += 1;  // Skip "("
                    char* ip_end = strchr(ip_start, ')');
                    if (ip_end) {
                        *ip_end           = '\0';
                        current_device.ip = ip_start;
                    }
                }
                else {
                    // Case 2: Format like "Nmap scan report for 192.168.31.1"
                    // Check if the remaining string is an IP address
                    char* end_ptr   = name_start;
                    bool  is_ip     = true;
                    int   dot_count = 0;

                    while (*end_ptr != ' ' && *end_ptr != '\n' && *end_ptr != '\0') {
                        if (*end_ptr == '.') {
                            dot_count++;
                        }
                        else if (!isdigit(*end_ptr)) {
                            is_ip = false;
                        }
                        end_ptr++;
                    }

                    if (is_ip && dot_count == 3) {
                        // It's an IP address
                        char temp_ip[16];
                        strncpy(temp_ip, name_start, end_ptr - name_start);
                        temp_ip[end_ptr - name_start] = '\0';
                        current_device.ip             = temp_ip;
                    }
                    else {
                        // It's a name
                        char temp_name[128];
                        strncpy(temp_name, name_start, end_ptr - name_start);
                        temp_name[end_ptr - name_start] = '\0';
                        current_device.name             = temp_name;
                        // Clean up name
                        current_device.name.erase(current_device.name.find_last_not_of(" \n\t") + 1);
                    }
                }
            }

            // Extract MAC and vendor info
            if (strstr(buffer, "MAC Address:")) {
                extract_mac_vendor(buffer, current_device.mac, current_device.vendor);
            }

            // Start of port section
            if (strstr(buffer, "PORT")) {
                in_port_section = true;
                // Skip the header line
                continue;
            }

            // Parse port information
            if (in_port_section) {
                // Skip lines that are not port entries
                if (!isdigit(buffer[0])) {
                    // Check if this is the end of port section
                    if (strstr(buffer, "Nmap done:")) {
                        in_port_section = false;
                    }
                    continue;
                }

                // Extract port information
                int port;
                if (extract_port_info(buffer, port)) {
                    current_device.open_ports.push_back(port);
                }
            }

            // End of port section
            if (in_port_section && strstr(buffer, "Nmap done:")) {
                in_port_section = false;
            }
        }
        pclose(pipe);
        SystimeDelaySync();
    }
    // Add the last device
    if (device_started && !current_device.ip.empty()) {
        devices.push_back(current_device);
    }

    return devices;
}

vector<Device> scan_network_ports(const string& ports, const vector<string>& keywords)
{
    // Check if nmap is available
    string nmap_path = "/userdata/nmap";

    DEBUG_LOG_LINE("[DEBUG] Using nmap at: " << nmap_path);

    // Step 1: Get wlan0 IP
    string wlan0_ip = get_wlan0_ip();
    if (wlan0_ip.empty()) {
        cerr << "Failed to get wlan0 IP" << endl;
        return vector<Device>();
    }
    DEBUG_LOG_LINE("[DEBUG] Found IP: " << wlan0_ip);

    // Step 2: Get network segment
    string network_segment = get_network_segment(wlan0_ip);
    if (network_segment.empty()) {
        cerr << "Failed to get network segment" << endl;
        return vector<Device>();
    }
    DEBUG_LOG_LINE("[DEBUG] Network segment: " << network_segment);

    // Step 3: Scan network for live hosts
    int camera_scan_way = Rv1106::Config::manager.GetCameraScanWay();
    vector<string> live_hosts = scan_network(network_segment, nmap_path, camera_scan_way);
    if (live_hosts.empty()) {
        cerr << "No live hosts found" << endl;
        return vector<Device>();
    }

    // Step 4: Scan ports on live hosts
    vector<Device> devices = scan_ports(live_hosts, ports, nmap_path);

    vector<int> ports_list = {80, 8000, 8899, 9000, 34567, 37777};
    // Step 5: HTTP keyword detection
    for (auto& device : devices) {
        for (int port : device.open_ports) {
            if (std::find(ports_list.begin(), ports_list.end(), port) != ports_list.end()) {
                string content = http_get(device.ip, port);
                if (!content.empty()) {
                    string found_keyword = search_keyword(content, keywords);
                    if (!found_keyword.empty()) {
                        device.keyword = found_keyword;
                        DEBUG_LOG_LINE("[DEBUG] Found keyword '" << found_keyword << "' on " << device.ip << ":"
                                                                 << port);
                    }
                }
            }
        }
    }

    return devices;
}

string http_get(const string& ip, int port, int timeout_sec)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        DEBUG_LOG_LINE("[DEBUG] Failed to create socket");
        return "";
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port   = htons(port);

    if (inet_pton(AF_INET, ip.c_str(), &server_addr.sin_addr) <= 0) {
        DEBUG_LOG_LINE("[DEBUG] Invalid IP address: " << ip);
        close(sock);
        return "";
    }

    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int connect_result = connect(sock, (struct sockaddr*)&server_addr, sizeof(server_addr));
    if (connect_result < 0) {
        if (errno != EINPROGRESS) {
            DEBUG_LOG_LINE("[DEBUG] Connect failed for " << ip << ":" << port);
            close(sock);
            return "";
        }
    }

    fd_set write_fds;
    FD_ZERO(&write_fds);
    FD_SET(sock, &write_fds);
    struct timeval tv;
    tv.tv_sec  = timeout_sec;
    tv.tv_usec = 0;

    int select_result = select(sock + 1, NULL, &write_fds, NULL, &tv);
    if (select_result <= 0) {
        DEBUG_LOG_LINE("[DEBUG] Connect timeout for " << ip << ":" << port);
        close(sock);
        return "";
    }

    int       error = 0;
    socklen_t len   = sizeof(error);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &len);
    if (error != 0) {
        DEBUG_LOG_LINE("[DEBUG] Connect error for " << ip << ":" << port);
        close(sock);
        return "";
    }

    fcntl(sock, F_SETFL, flags);

    string request = "GET / HTTP/1.1\r\nHost: " + ip + "\r\nConnection: close\r\n\r\n";
    if (send(sock, request.c_str(), request.length(), 0) < 0) {
        DEBUG_LOG_LINE("[DEBUG] Send failed for " << ip << ":" << port);
        close(sock);
        return "";
    }

    string response;
    char   buffer[4096];
    FD_SET(sock, &write_fds);
    tv.tv_sec  = timeout_sec;
    tv.tv_usec = 0;

    while (true) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock, &read_fds);
        tv.tv_sec  = timeout_sec;
        tv.tv_usec = 0;

        select_result = select(sock + 1, &read_fds, NULL, NULL, &tv);
        if (select_result <= 0) {
            break;
        }

        int bytes_read = recv(sock, buffer, sizeof(buffer) - 1, 0);
        if (bytes_read <= 0) {
            break;
        }
        buffer[bytes_read] = '\0';
        response += buffer;
    }

    close(sock);
    return response;
}

string search_keyword(const string& content, const vector<string>& keywords)
{
    for (const string& keyword : keywords) {
        if (content.find(keyword) != string::npos) {
            return keyword;
        }
    }
    return "";
}
