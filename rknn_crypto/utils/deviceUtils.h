//
// Created by ThinkPad on 2021-06-09.
//

#ifndef FACELICENSE_DEVICEUTILS_H
#define FACELICENSE_DEVICEUTILS_H

#include <string>

using namespace std;

class deviceUtils
{
public:
    static string getId();
    static string getIp();
    static string getMac();
};
#endif  // FACELICENSE_DEVICEUTILS_H
