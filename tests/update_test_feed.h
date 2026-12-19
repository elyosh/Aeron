/* This file holds an update feed signed by `openssl pkeyutl -sign -rawin`,
 * and the public key that matches. tests/update_test_feed.py made it with
 * OpenSSL 3.6.2 7 Apr 2026. Don't edit it: run the script again. */

static const uint8_t k_openssl_key[32] = {
	0x89, 0x03, 0xdd, 0x0e, 0x77, 0x9f, 0x76, 0x0c,
	0x13, 0xd3, 0x38, 0xae, 0x64, 0x7d, 0xb0, 0xee,
	0x58, 0x75, 0x0a, 0x70, 0xea, 0x3e, 0x17, 0x5d,
	0xf7, 0x83, 0xc6, 0xb6, 0x72, 0x5b, 0x6e, 0xdb,
};

static const char k_openssl_feed[] =
	"Xq48uUKItGvD69DH/yl4IMOYfApGsar2RGzOupCest/RMJqHv97wPxSMhQVTx/UM3Q2AGUUd/CzG70WwhGPWBQ==\n"
	"{\n"
	"  \"format\": 1,\n"
	"  \"channel\": \"development\",\n"
	"  \"build\": 1532,\n"
	"  \"version\": \"70a22b3\",\n"
	"  \"commit\": \"70a22b310abaeb96693a02865ae70cb074f1872d\",\n"
	"  \"date\": \"2026-12-13T22:04:00Z\",\n"
	"  \"notes\": [\n"
	"    \"Fix the mod import crash with the NVIDIA driver on Wayland\",\n"
	"    \"Light the Death Star tunnel with baked interior light\"\n"
	"  ],\n"
	"  \"notes_url\": \"https://example.org/releases/development\",\n"
	"  \"packages\": {\n"
	"    \"windows-x86_64\": {\n"
	"      \"url\": \"https://example.org/download/game-70a22b3-windows-x86_64-update.tar.zst\",\n"
	"      \"size\": 51234567,\n"
	"      \"unpacked_size\": 143000000,\n"
	"      \"sha512\": \"50f484b4c9db848e3c77435927347da62838dbe99f1590cd049f37ab3f5e87a9ccdd69231a7c2ef9ef2a18cb395fdfc1a64954fd10866a8397f5b48e85a79ae9\",\n"
	"      \"min_os\": \"10.0.17763\",\n"
	"      \"updater\": 1,\n"
	"      \"config_version\": 2\n"
	"    },\n"
	"    \"linux-x86_64\": {\n"
	"      \"url\": \"https://example.org/download/game-70a22b3-linux-x86_64-update.tar.zst\",\n"
	"      \"size\": 51234568,\n"
	"      \"unpacked_size\": 143000001,\n"
	"      \"sha512\": \"738e21f41c4c040b599c9d2b5cd32d4e10a4f1256ffa7b47cb2cc2677b7872860c77276793c1feff91b2515cd1d51754da96771f757af6e46ea2569bc2667edf\",\n"
	"      \"min_os\": \"2.31\",\n"
	"      \"updater\": 1,\n"
	"      \"config_version\": 2\n"
	"    },\n"
	"    \"macos-arm64\": {\n"
	"      \"url\": \"https://example.org/download/game-70a22b3-macos-arm64-update.tar.zst\",\n"
	"      \"size\": 51234569,\n"
	"      \"unpacked_size\": 143000002,\n"
	"      \"sha512\": \"8b176d1efcbbe8286e2ac2275e780c460d1bf746d7c3f1db5158c4ef7922dcd57db2104b88e4cff1c9e5c16ff93011bf51c83515860c613e645d867842731cfe\",\n"
	"      \"min_os\": \"13.0\",\n"
	"      \"updater\": 1,\n"
	"      \"config_version\": 2\n"
	"    }\n"
	"  }\n"
	"}\n";
