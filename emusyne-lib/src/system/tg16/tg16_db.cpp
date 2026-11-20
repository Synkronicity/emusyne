#include <cstring>

#include "tg16_db.h"
#include "nanosha256.h"

namespace TG16 {

static const char *const SGX_SHA256[] = {
    "37e06510dd88a5d84534aadddfbef87e6de0e15ef548c7e2bff4b2516e5404f8",
    "5006f2da9cb645312a0c589044df50d3f97106d2d2291bf9883dacf98960c2fe",
    "9382f5b83afe8280dbbdc8801b0a1fa1e2cc2d6085128abf511670f285fb1489",
    "5f3b430e34c79218a9f89a403a286037b2fb172b528373df5ba70aedbecd36d7",
    "e361ebaebec7f79a3f07ae8c92deafd4bbc503de44bc496e8f0d27ae6a8deda5",
    "303f8bbaba8f9e5af5d18e282ecedc62db942f28844bf37084c120e0e6be173a",
    "f02f906d79d88a95efb11391bd5e6c4a570e1d4b0e5ab4412146fc8f19320021",
    "e267e34db1e0c9b2492f1c57d54c3d6b073df7a4a32bc0707b4459ae09c7737b",
    "3e830b9a777a7fa8d1e7e03f56b0db3dab93c56af3967b395d49083b6653ead9",
};

static void sha256_hex(const u8 *data, u32 size, char out[65])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, data, size);
    u8 h[32];
    SHA256_Final(h, &ctx);
    static const char hx[] = "0123456789abcdef";
    for (u32 i = 0; i < 32; i++) { out[i * 2] = hx[h[i] >> 4]; out[i * 2 + 1] = hx[h[i] & 15]; }
    out[64] = 0;
}

static bool match(const char *hex)
{
    for (const char *s : SGX_SHA256) if (!strcmp(s, hex)) return true;
    return false;
}

bool rom_is_supergrafx(const u8 *data, u32 size)
{
    if (!data || size == 0) return false;
    char hex[65];
    sha256_hex(data, size, hex);
    if (match(hex)) return true;
    if ((size & 0x1FFF) == 0x200) {
        sha256_hex(data + 0x200, size - 0x200, hex);
        return match(hex);
    }
    return false;
}

}
