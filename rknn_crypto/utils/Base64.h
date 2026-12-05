//
// Created by DELL on 2021/5/7.
//

#ifndef FACELICENSE_BASE64_H
#define FACELICENSE_BASE64_H

#include <cstring>
#include <string>
#include <vector>

#include <openssl/buffer.h>
#include <openssl/evp.h>

class Base64
{
public:
    static std::string encode(const std::string& input)
    {
        BIO *    bio, *b64;
        BUF_MEM* bufferPtr;
        b64 = BIO_new(BIO_f_base64());
        bio = BIO_new(BIO_s_mem());
        BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
        bio = BIO_push(b64, bio);

        BIO_write(bio, input.c_str(), input.length());
        BIO_flush(bio);
        BIO_get_mem_ptr(bio, &bufferPtr);
        BIO_set_close(bio, BIO_CLOSE);

        std::string output(bufferPtr->data, bufferPtr->length);
        BIO_free_all(bio);

        return output;
    }

    static std::string decode(const std::string& input)
    {
        BIO *          bio, *b64;
        int            length = input.length();
        unsigned char* buffer = new unsigned char[length];
        memset(buffer, 0, length);

        b64 = BIO_new(BIO_f_base64());
        BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
        bio = BIO_new_mem_buf((void*)input.c_str(), length);
        bio = BIO_push(b64, bio);

        int decodedLength = BIO_read(bio, buffer, length);

        BIO_free_all(bio);

        std::string decoded((char*)buffer, decodedLength);
        delete[] buffer;

        return decoded;
    }
};

#endif  // FACELICENSE_BASE64_H
