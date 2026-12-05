#ifndef NETWORK_SCANNER_H
#define NETWORK_SCANNER_H

#ifndef RV1106_ENABLE_NETSCAN
#define RV1106_ENABLE_NETSCAN 1
#endif

#include <vector>
#include <string>

using namespace std;

class Device {
public:
    string ip;
    string name;
    string vendor;
    string mac;
    vector<int> open_ports;
    string keyword;

    Device() : ip(""), name(""), vendor(""), mac(""), keyword("") {}
};

#if RV1106_ENABLE_NETSCAN
string get_wlan0_ip();
string get_network_segment(const string& ip);
vector<string> scan_network(const string& network_segment, const string& nmap_path, int camera_scan_way);
vector<Device> scan_ports(const vector<string>& live_hosts, const string& ports, const string& nmap_path);
vector<Device> scan_network_ports(const string& ports, const vector<string>& keywords);
string http_get(const string& ip, int port, int timeout_sec = 5);
string search_keyword(const string& content, const vector<string>& keywords);
#else
inline vector<Device> scan_network_ports(const string&, const vector<string>&) { return {}; }
#endif

#endif // NETWORK_SCANNER_H
