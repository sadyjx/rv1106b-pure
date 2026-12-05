//
// Created by DELL on 2021/5/7.
//

#include <string>

#include "../utils/FileUtil.h"
#include "../utils/log.h"
#include "LicenseFile.h"

using namespace std;

string LicenseFile::m_path = "./license.txt";

/**
 * @brief   Dump license file to string
 * @return  The license file content string
 * */
std::string LicenseFile::toStr() { return FileUtil::get(m_path); }

/**
 * @brief   Cover license file with @content
 * @param   content:    The new file content
 * */
void LicenseFile::cover(const std::string& content) { FileUtil::put(m_path, content); }

/**
 * @brief   Clear license file
 * */
void LicenseFile::clear()
{
    if (FileUtil::exist(LicenseFile::m_path)) {
        if (!FileUtil::remove(m_path)) {
            LOGW("Remove license file failed");
            throw std::exception();
        }
    }
}
