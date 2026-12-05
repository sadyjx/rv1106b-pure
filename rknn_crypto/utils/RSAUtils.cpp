//
// Created by DELL on 2021/5/8.
//

#include "RSAUtils.h"
#include "log.h"
#include <iostream>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <string>

#include "Base64.h"

using namespace std;

static const char* publicKeyStr
    = "-----BEGIN RSA PUBLIC KEY-----\n"
      "MIGJAoGBAMxmxZ3KsF/RRX4DV9xWP5Yh0dRXoEvnHGVGZJmZv/aw0UPnDcLfQ9u5\n"
      "v5mPOvPLVKtC1dQNR2yOAG20dRFDdb6IeP/JIQn4YVE8Eb9N6qf+KLJ6v+kuj5hD\n"
      "HjA4j+0apiFAO9vNV+x61nnrPznzpqrG4V3Cq7m8f5MbFzJsG87NAgMBAAE=\n"
      "-----END RSA PUBLIC KEY-----";

static const char* privateKeyStr
    = "-----BEGIN PRIVATE KEY-----\n"
      "MIICdQIBADANBgkqhkiG9w0BAQEFAASCAl8wggJbAgEAAoGBAMxmxZ3KsF/RRX4D\n"
      "V9xWP5Yh0dRXoEvnHGVGZJmZv/aw0UPnDcLfQ9u5v5mPOvPLVKtC1dQNR2yOAG20\n"
      "dRFDdb6IeP/JIQn4YVE8Eb9N6qf+KLJ6v+kuj5hDHjA4j+0apiFAO9vNV+x61nnr\n"
      "PznzpqrG4V3Cq7m8f5MbFzJsG87NAgMBAAECgYAHRTWMvq+mLNhTBTVBaqucKwue\n"
      "s6ze3kjUh7E0Lx4/R6ad4BtNcz8OPaMQHXfcQZR7UKcwlyCoqWa1quhKFaibrsHG\n"
      "yKhSRtWSCls3m2RQBcAEZ8IF3JQx6I/a+U3kLLM8W2wI6lWuUCIpvLQg8pzPmhTn\n"
      "OVbBUHNxc5mk+IyrgQJBAPp5fUvVXIivfLgDFH428bmI3kAHpxYzs/bkqhofqxWb\n"
      "mSlkAnL64pXeALrBubfI7qluEBJaMPifoGt0A0pBzYECQQDQ6RfAYAK2f+vltHQ3\n"
      "/ob5dQvQXeZPl6BPJH+hkchm7/eVzEo+gRkuB/aN/UmbwaunX/W5QLldijUarur8\n"
      "Xn9NAkAgY/OTCe1kc6UiOqu8wqgxwQRUrWirE1aTd/CTXkMGkU+WLauvaMhCbyoS\n"
      "/JhiruZGHMiRRv6MOEBLhP4j7SyBAkBLPeikDPBtMp2P2fKRyEZsyk86+Nbei8nd\n"
      "N1QQqST4ji0p8q463Nxoy81tTnCYfKSKX/Fsi3c3zXNa7O0NgCtxAkBhV0xPXdFu\n"
      "k7sDjAsa3QJBlPrRFnNUWWMaFvab7VFx7m/dqJ/yjtgNHBfFSK9cY2qYXPD4JlxJ\n"
      "iGaE2ZzNi83A\n"
      "-----END PRIVATE KEY-----";

static RSA* loadPublicKey(const char* publicKeyStr)
{
    BIO* bio = BIO_new_mem_buf(publicKeyStr, -1);
    if (!bio) {
        cerr << "Error creating BIO from public key string." << endl;
        return nullptr;
    }

    RSA* rsa = PEM_read_bio_RSAPublicKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);

    if (!rsa) {
        ERR_print_errors_fp(stderr);
        cerr << "Error loading public key." << endl;
    }

    return rsa;
}

// 函数用于加载私钥
static RSA* loadPrivateKey(const char* privateKeyStr)
{
    BIO* bio = BIO_new_mem_buf(privateKeyStr, -1);
    if (!bio) {
        cerr << "Error creating BIO from private key string." << endl;
        return nullptr;
    }

    RSA* rsa = PEM_read_bio_RSAPrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);

    if (!rsa) {
        ERR_print_errors_fp(stderr);
        cerr << "Error loading private key." << endl;
    }

    return rsa;
}

// 使用公钥加密数据
static int
rsaEncrypt(RSA* rsa, const unsigned char* plaintext, int plaintextLen, unsigned char* ciphertext)
{
    return RSA_public_encrypt(plaintextLen, plaintext, ciphertext, rsa, RSA_PKCS1_PADDING);
}

// 使用私钥解密数据
static int
rsaDecrypt(RSA* rsa, const unsigned char* ciphertext, int ciphertextLen, unsigned char* plaintext)
{
    return RSA_private_decrypt(ciphertextLen, ciphertext, plaintext, rsa, RSA_PKCS1_PADDING);
}

/**
 * @brief   RSA decrypt
 * @param   ciphertext  The ciphertext to decrpty
 * @param   privateKey  The private key
 * @return  Return the decrypt plaintext on success, or "" on failure
 * */
string RSAUtils::decrypt(const string& ciphertext, const string& _privateKey)
{
    RSA* key = loadPrivateKey(privateKeyStr);
    if (!key)
        return "";

    string  c = Base64::decode(ciphertext);
    uint8_t plaintext[RSA_size(key)];
    int     len = rsaDecrypt(key, (const unsigned char*)c.data(), c.size(), plaintext);
    RSA_free(key);
    return len == -1 ? "" : string(plaintext, plaintext + len);
}

/**
 * @brief   RSA encrypt
 * @param   plaintext:  The plaintext to be encrypt
 * @param   publicKey:  The public key to encrypt
 * @return  Return the encrypted ciphertext on success, or "" on failure
 * */
string RSAUtils::encrypt(const string& plaintext, const string& _publicKey)
{
    RSA* key = loadPublicKey(publicKeyStr);
    if (!key)
        return "";

    uint8_t ciphertext[RSA_size(key)];
    int len = rsaEncrypt(key, (const unsigned char*)plaintext.data(), plaintext.size(), ciphertext);
    RSA_free(key);
    return len == -1 ? "" : Base64::encode(string(ciphertext, ciphertext + len));
}