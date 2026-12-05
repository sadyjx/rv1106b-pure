//
// Created by DELL on 2021/5/7.
//

#ifndef FACELICENSE_LICENSEFILE_H
#define FACELICENSE_LICENSEFILE_H

#include "../utils/FileUtil.h"
#include <string>

using namespace std;

class LicenseFile
{
public:
    static void setPath(const string& path) { m_path = path; }

    static string toStr();
    static void   cover(const string& content);
    static void   clear();

    static bool exist() { return FileUtil::exist(m_path); }

private:
    static string m_path;
};

#endif  // FACELICENSE_LICENSEFILE_H
