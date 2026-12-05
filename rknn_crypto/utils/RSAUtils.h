//
// Created by DELL on 2021/5/8.
//

#ifndef FACELICENSE_RSAUTILS_H
#define FACELICENSE_RSAUTILS_H

#include <string>

using namespace std;

class RSAUtils
{
public:
    static string decrypt(const string& ciphertext, const string& privateKey = "");
    static string encrypt(const string& plaintext, const string& publicKey = "");
};

#endif  // FACELICENSE_RSAUTILS_H
