#include <gtest/gtest.h>
#include "core/game/RocketLeagueCameraSave.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace {
    using namespace RocketLeagueCameraSave;
    using Json = nlohmann::json;
    const std::array<unsigned char, 32> key = {0xD7, 0x8C, 0x32, 0x4A, 0x94, 0x42, 0x94, 0x3C, 0x6D, 0x65, 0xCE, 0x98, 0x81, 0x85, 0x4C, 0x41, 0x68, 0x99, 0x22, 0x0C, 0xC7, 0xA1, 0x46, 0x40, 0x93, 0x9B, 0x96, 0x3C, 0x93, 0x2A, 0x6F, 0xAF};
    void u32(std::string& s, uint32_t n) {
        for (int i = 0; i < 4; ++i)
            s.push_back(char(n >> (8 * i)));
    }
    uint32_t read32(std::string_view s, size_t p) {
        return uint32_t((unsigned char)s[p]) | uint32_t((unsigned char)s[p + 1]) << 8 | uint32_t((unsigned char)s[p + 2]) << 16 | uint32_t((unsigned char)s[p + 3]) << 24;
    }
    void ue(std::string& s, std::string_view value) {
        u32(s, uint32_t(value.size() + 1));
        s.append(value);
        s.push_back(0);
    }
    uint32_t crc(std::string_view s) {
        uint32_t c = ~uint32_t(0xEFCBF201);
        for (unsigned char b : s) {
            c ^= uint32_t(b) << 24;
            for (int i = 0; i < 8; ++i)
                c = (c << 1) ^ ((c & 0x80000000u) ? 0x04C11DB7u : 0);
        }
        return ~c;
    }
    std::string cipher(std::string input, bool encrypt) {
        BCRYPT_ALG_HANDLE a = nullptr;
        BCRYPT_KEY_HANDLE k = nullptr;
        ULONG written = 0;
        EXPECT_GE(BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, nullptr, 0), 0);
        EXPECT_GE(BCryptSetProperty(a, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)), sizeof(BCRYPT_CHAIN_MODE_ECB), 0), 0);
        EXPECT_GE(BCryptGenerateSymmetricKey(a, &k, nullptr, 0, const_cast<PUCHAR>(key.data()), ULONG(key.size()), 0), 0);
        std::string out(input.size(), 0);
        NTSTATUS status = encrypt ? BCryptEncrypt(k, (PUCHAR)input.data(), ULONG(input.size()), nullptr, nullptr, 0, (PUCHAR)out.data(), ULONG(out.size()), &written, 0)
                                  : BCryptDecrypt(k, (PUCHAR)input.data(), ULONG(input.size()), nullptr, nullptr, 0, (PUCHAR)out.data(), ULONG(out.size()), &written, 0);
        EXPECT_GE(status, 0);
        EXPECT_EQ(written, out.size());
        BCryptDestroyKey(k);
        BCryptCloseAlgorithmProvider(a, 0);
        return out;
    }
    std::string field(std::string_view name, std::string_view type, std::string_view data) {
        std::string s;
        ue(s, name);
        ue(s, type);
        u32(s, uint32_t(data.size()));
        u32(s, 0);
        s += data;
        return s;
    }
    std::string floatField(std::string_view name, float f) {
        uint32_t bits;
        std::memcpy(&bits, &f, 4);
        std::string data;
        u32(data, bits);
        return field(name, "FloatProperty", data);
    }
    std::string camera(bool populated, bool fov) {
        std::string object;
        u32(object, 0xffffffff);
        object += field("Unrelated", "IntProperty", std::string("\x78\x56\x34\x12", 4));
        if (populated) {
            std::string body = floatField("CameraAccelRate", 3.5f);
            if (fov)
                body += floatField("FOV", 110.f);
            else
                body += floatField("Pitch", -4.f);
            ue(body, "None");
            ue(object, "Camera");
            ue(object, "StructProperty");
            u32(object, uint32_t(body.size()));
            u32(object, 0);
            ue(object, "ProfileCameraSettings");
            object += body;
        }
        ue(object, "None");
        return object;
    }
    std::string makeSave(bool populated = true, bool fov = true, bool extra = true) {
        std::string root;
        u32(root, 0xffffffff);
        ue(root, "None");
        std::string first = camera(populated, fov), second = camera(false, false);
        std::string data;
        u32(data, 0xF005BA11);
        u32(data, 0x7fffffff);
        u32(data, 1);
        u32(data, 2);
        u32(data, 3);
        u32(data, uint32_t(4 + root.size() + first.size() + (extra ? second.size() : 0)));
        data += root;
        data += first;
        if (extra) data += second;
        u32(data, extra ? 2 : 1);
        ue(data, "TAGame.ProfileCameraSave_TA");
        u32(data, uint32_t(4 + root.size()));
        u32(data, 0);
        if (extra) {
            ue(data, "TAGame.ProfileCameraSave_TA");
            u32(data, uint32_t(4 + root.size() + first.size()));
            u32(data, 1);
        }
        data.resize((data.size() + 15) & ~size_t(15), 0);
        std::string encrypted = cipher(data, true), result;
        u32(result, uint32_t(encrypted.size()));
        u32(result, crc(encrypted));
        result += encrypted;
        result += "footer";
        return result;
    }
    std::string plaintext(const std::string& save) {
        return cipher(save.substr(8, read32(save, 0)), false);
    }
    TEST(RocketLeagueCameraSave, TransfersPresenceAndPreservesOtherDataAndLaterObject) {
        const auto source = makeSave(true, true);
        const auto destination = makeSave(true, false);
        auto preset = ExportPreset(source);
        ASSERT_TRUE(preset);
        auto imported = ApplyPreset(destination, *preset);
        ASSERT_TRUE(imported);
        auto roundTrip = ExportPreset(*imported);
        ASSERT_TRUE(roundTrip);
        EXPECT_EQ(Json::parse(*preset), Json::parse(*roundTrip));
        auto values = Json::parse(*roundTrip)["camera"];
        EXPECT_EQ(values["FOV"], 110);
        EXPECT_FALSE(values.contains("Pitch"));
        auto decoded = plaintext(*imported);
        EXPECT_NE(decoded.find(floatField("CameraAccelRate", 3.5f)), std::string::npos);
        EXPECT_NE(decoded.find(field("Unrelated", "IntProperty", std::string("\x78\x56\x34\x12", 4))), std::string::npos);
        EXPECT_EQ(imported->substr(8 + read32(*imported, 0)), "footer");
        auto unchanged = ApplyPreset(*imported, *preset);
        ASSERT_TRUE(unchanged);
        EXPECT_EQ(*unchanged, *imported);
    }
    TEST(RocketLeagueCameraSave, AddsMissingStructAndRemovesAbsentFields) {
        auto source = ExportPreset(makeSave(true, false, false));
        ASSERT_TRUE(source);
        auto imported = ApplyPreset(makeSave(false, false, false), *source);
        ASSERT_TRUE(imported);
        auto exported = ExportPreset(*imported);
        ASSERT_TRUE(exported);
        EXPECT_EQ(Json::parse(*source), Json::parse(*exported));
        auto empty = ApplyPreset(*imported, R"({"version":1,"camera":{}})");
        ASSERT_TRUE(empty);
        auto result = ExportPreset(*empty);
        ASSERT_TRUE(result);
        EXPECT_TRUE(Json::parse(*result)["camera"].empty());
    }
    TEST(RocketLeagueCameraSave, TransfersCameraTogglesAndPresetWithoutLeavingDestinationOverrides) {
        const auto destination = ApplyPreset(
            makeSave(), R"({"version":1,"camera":{"FOV":100,"bEnableCameraShake":true,"bInvertSwivelPitch":true}})");
        ASSERT_TRUE(destination);
        constexpr auto preset = R"({"version":1,"camera":{"FOV":110,"bEnableCameraShake":false,"bUseBallCamIndicator":true,"CameraSettingsPreset":"CameraSettingsPreset_Custom"}})";
        const auto imported = ApplyPreset(*destination, preset);
        ASSERT_TRUE(imported);
        const auto exported = ExportPreset(*imported);
        ASSERT_TRUE(exported);
        EXPECT_EQ(Json::parse(*exported), Json::parse(preset));
    }

    TEST(RocketLeagueCameraSave, RejectsInvalidInputAndCorruption) {
        EXPECT_FALSE(IsValidPreset(R"({"version":2,"camera":{}})"));
        EXPECT_FALSE(IsValidPreset(R"({"version":1,"camera":{"FOV":"110"}})"));
        EXPECT_FALSE(IsValidPreset(R"({"version":1,"camera":{"CameraKBM":1}})"));
        EXPECT_FALSE(IsValidPreset("{"));
        auto save = makeSave();
        save[9] ^= 1;
        EXPECT_FALSE(ExportPreset(save));
        EXPECT_FALSE(ApplyPreset(save, R"({"version":1,"camera":{}})"));
        EXPECT_FALSE(ExportPreset("short"));
    }
}
