#include <algorithm>
#include <cstring>
#include <iostream>
#include <openssl/aes.h>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <string>

#include "log.h"

#include "AESUtils.h"
#include "utils/Base64.h"

using namespace std;

string iv = "0123456789ABCDEF";

// 函数：使用AES-128-CBC模式进行加密
std::string
aes_128_cbc_encrypt(const std::string& plaintext, const std::string& key, const std::string& iv)
{
    EVP_CIPHER_CTX* ctx;
    int             len;
    int             ciphertextLen = 0;

    ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, (const unsigned char*)key.c_str(),
                       (const unsigned char*)iv.c_str());

    vector<uint8_t> out(1000 + AES_BLOCK_SIZE);
    for (int i = 0; i < plaintext.size();) {
        int tl = min(1000, int(plaintext.size() - i));
        EVP_EncryptUpdate(ctx, out.data() + ciphertextLen, &len,
                          (const unsigned char*)plaintext.c_str() + i, tl);
        i += tl;
        ciphertextLen += len;
        out.reserve(out.size() + 1000);
    }

    // EVP_EncryptUpdate(ctx, out.data(), &len, (const unsigned char*)plaintext.c_str(),
    //                   plaintext.length());
    // ciphertextLen = len;

    EVP_EncryptFinal_ex(ctx, out.data() + ciphertextLen, &len);
    ciphertextLen += len;

    EVP_CIPHER_CTX_free(ctx);

    return Base64::encode(string((char*)out.data(), ciphertextLen));
}

// 函数：使用AES-128-CBC模式进行解密
std::string
aes_128_cbc_decrypt(const std::string& ciphertext, const std::string& key, const std::string& iv)
{
    EVP_CIPHER_CTX* ctx;
    int             len;
    int             plaintextLen = 0;

    ctx = EVP_CIPHER_CTX_new();
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, (const unsigned char*)key.c_str(),
                       (const unsigned char*)iv.c_str());

    std::string decodedCiphertext = Base64::decode(ciphertext);

    vector<uint8_t> out(1000 + AES_BLOCK_SIZE);
    for (int i = 0; i < decodedCiphertext.size();) {
        int tl = min(1000, int(decodedCiphertext.size() - i));
        EVP_DecryptUpdate(ctx, out.data() + plaintextLen, &len,
                          (const unsigned char*)decodedCiphertext.data() + i, tl);
        i += tl;
        plaintextLen += len;
        out.reserve(out.size() + 1000);
    }

    // EVP_DecryptUpdate(ctx, out.data(), &len, (const unsigned char*)decodedCiphertext.data(),
    //                   decodedCiphertext.size());
    // plaintextLen = len;

    EVP_DecryptFinal_ex(ctx, out.data() + plaintextLen, &len);
    plaintextLen += len;

    EVP_CIPHER_CTX_free(ctx);

    return std::string((char*)out.data(), plaintextLen);
}

string AESUtils::decrypt(const string& ciphertext, const string& key)
{
    return aes_128_cbc_decrypt(ciphertext, key, iv);
}
string AESUtils::encrypt(const string& plaintext, const string& key)
{
    return aes_128_cbc_encrypt(plaintext, key, iv);
}

/**
 * MD5签名
 * @param srcStr 签名字符串
 * @return 签名后的hex
 */
string AESUtils::md5(const std::string& srcStr)
{
    try {
        std::string encodedStr;
        std::string encodedHexStr;
        // 调用md5哈希
        unsigned char mdStr[33] = {0};
        MD5((const unsigned char*)srcStr.c_str(), srcStr.length(), mdStr);

        // 哈希后的字符串
        encodedStr = std::string((const char*)mdStr);
        // 哈希后的十六进制串 32字节
        char buf[65] = {0};
        char tmp[3]  = {0};
        for (int i = 0; i < 32; i++) {
            sprintf(tmp, "%02x", mdStr[i]);
            strcat(buf, tmp);
        }
        buf[32]       = '\0';  // 后面都是0，从32字节截断
        encodedHexStr = std::string(buf);
        return encodedHexStr;
    }
    catch (...) {
        LOGE("[MD5] encrypt failed");
    }
    return "";
}
