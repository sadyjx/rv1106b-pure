//
// Created by DELL on 2021/5/7.
//

#ifndef FACELICENSE_FILEUTIL_H
#define FACELICENSE_FILEUTIL_H

#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string>
#include <sstream>
#include <fstream>

class FileUtil{
public:
    /**
     * @brief       Get @path file content
     *
     * @throw       std::exception() on open file failed
     *
     * @param[in]   path: The file path
     * @return      The file content string
     * */
    static std::string get( const std::string& path )
    {
        std::ifstream ifs( path );
        if ( ifs.is_open() ) {
            std::stringstream ss;
            ss << ifs.rdbuf();
            ifs.close();
            return ss.str();
        }
        throw std::exception();
    }

    /**
     * @brief   Dump @content to file
     *
     * @throw   std::exception() on open file failed
     *
     * @param   path:   The file path
     * @param   content:The new file content
     * */
    static void put( const std::string& path, const std::string& content )
    {
        std::ofstream ofs( path, std::ios_base::out | std::ios_base::trunc );
        if ( ofs.is_open() ) {
            ofs << content;
            ofs.close();
            return;
        }
        throw std::exception();
    }

    /**
     * @brief   Return true if @path file exist
     * */
    static bool exist( const std::string& path )
    {
        return access(path.c_str(), F_OK) == 0;
    }

    /**
     * @brief   Create directory
     * */
    static bool mkdir( const std::string& path )
    {
        return ::mkdir( path.c_str(), 0775 ) == 0;
    }

    /**
     * @brief   Remove file
     * */
    static bool remove( const std::string& path )
    {
        return ::remove(path.c_str()) == 0;
    }
};

#endif //FACELICENSE_FILEUTIL_H
