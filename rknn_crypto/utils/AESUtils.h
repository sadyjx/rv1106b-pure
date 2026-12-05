//
// Created by DELL on 2021/5/8.
//

#ifndef FACELICENSE_AESUTILS_H
#define FACELICENSE_AESUTILS_H

#include <string>

using namespace std;
class AESUtils
{
public:
    static string decrypt(const string& ciphertext, const string& key);
    static string encrypt(const string& plaintext, const string& key);
    static string md5(const string& srcStr);

private:
    static const string AES;
    static const string CBC_PKCS5_PADDING;
    static const string IVSTR;
};

#endif  // FACELICENSE_AESUTILS_H
