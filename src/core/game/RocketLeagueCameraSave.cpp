#include "RocketLeagueCameraSave.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <climits>
#include <cstring>
#include <limits>
#include <vector>

namespace RocketLeagueCameraSave {
    namespace {
        using Json = nlohmann::json;
        using Bytes = std::string;
        constexpr std::array<unsigned char, 32> key = {0xD7, 0x8C, 0x32, 0x4A, 0x94, 0x42, 0x94, 0x3C, 0x6D, 0x65, 0xCE, 0x98, 0x81, 0x85, 0x4C, 0x41, 0x68, 0x99, 0x22, 0x0C, 0xC7, 0xA1, 0x46, 0x40, 0x93, 0x9B, 0x96, 0x3C, 0x93, 0x2A, 0x6F, 0xAF};
        constexpr std::array<std::string_view, 7> floats = {"FOV", "Distance", "Height", "Pitch", "Stiffness", "SwivelSpeed", "TransitionSpeed"};
        constexpr std::array<std::string_view, 3> bools = {"bEnableCameraShake", "bInvertSwivelPitch", "bUseBallCamIndicator"};
        constexpr std::string_view presetName = "CameraSettingsPreset";
        constexpr std::string_view objectName = "TAGame.ProfileCameraSave_TA";

        bool has(const auto& names, std::string_view name) {
            return std::find(names.begin(), names.end(), name) != names.end();
        }
        bool room(size_t pos, size_t count, size_t end) {
            return pos <= end && count <= end - pos;
        }
        uint32_t get32(std::string_view s, size_t p) {
            return uint32_t(static_cast<unsigned char>(s[p])) | (uint32_t(static_cast<unsigned char>(s[p + 1])) << 8) |
                   (uint32_t(static_cast<unsigned char>(s[p + 2])) << 16) | (uint32_t(static_cast<unsigned char>(s[p + 3])) << 24);
        }
        void put32(Bytes& s, size_t p, uint32_t v) {
            for (int i = 0; i < 4; ++i)
                s[p + i] = static_cast<char>(v >> (8 * i));
        }
        void append32(Bytes& s, uint32_t v) {
            for (int i = 0; i < 4; ++i)
                s.push_back(static_cast<char>(v >> (8 * i)));
        }
        void appendUE(Bytes& s, std::string_view value) {
            append32(s, static_cast<uint32_t>(value.size() + 1));
            s.append(value);
            s.push_back('\0');
        }
        bool readUE(std::string_view s, size_t& p, size_t end, std::string& out) {
            if (!room(p, 4, end)) return false;
            int32_t n = static_cast<int32_t>(get32(s, p));
            p += 4;
            if (n == 0) {
                out.clear();
                return true;
            }
            if (n == std::numeric_limits<int32_t>::min()) return false;
            size_t count = n < 0 ? size_t(-int64_t(n)) * 2 : size_t(n);
            if (!room(p, count, end) || count > 1024 * 1024) return false;
            out.clear();
            if (n > 0) {
                if (s[p + count - 1] != '\0') return false;
                out.assign(s.substr(p, count - 1));
                if (out.find('\0') != std::string::npos) return false;
            } else {
                if (count < 2 || s[p + count - 1] || s[p + count - 2]) return false;
                // Property and type names used here are ASCII. Other UTF-16 names stay opaque.
                for (size_t i = 0; i + 2 < count; i += 2) {
                    if (s[p + i + 1] || !s[p + i])
                        out.push_back('?');
                    else
                        out.push_back(s[p + i]);
                }
            }
            p += count;
            return true;
        }
        uint32_t crc(std::string_view data) {
            uint32_t c = ~uint32_t(0xEFCBF201);
            for (unsigned char b : data) {
                c ^= uint32_t(b) << 24;
                for (int i = 0; i < 8; ++i)
                    c = (c << 1) ^ ((c & 0x80000000u) ? 0x04C11DB7u : 0);
            }
            return ~c;
        }
        bool crypt(std::string_view in, Bytes& out, bool encrypt) {
            if (in.empty() || in.size() % 16 || in.size() > ULONG_MAX) return false;
            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_KEY_HANDLE handle = nullptr;
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) return false;
            bool ok = BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)), sizeof(BCRYPT_CHAIN_MODE_ECB), 0) >= 0 &&
                      BCryptGenerateSymmetricKey(alg, &handle, nullptr, 0, const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) >= 0;
            if (ok) {
                out.resize(in.size());
                ULONG written = 0;
                auto input = reinterpret_cast<PUCHAR>(const_cast<char*>(in.data()));
                auto output = reinterpret_cast<PUCHAR>(out.data());
                NTSTATUS status = encrypt ? BCryptEncrypt(handle, input, static_cast<ULONG>(in.size()), nullptr, nullptr, 0, output, static_cast<ULONG>(out.size()), &written, 0)
                                          : BCryptDecrypt(handle, input, static_cast<ULONG>(in.size()), nullptr, nullptr, 0, output, static_cast<ULONG>(out.size()), &written, 0);
                ok = status >= 0 && written == out.size();
            }
            if (handle) BCryptDestroyKey(handle);
            BCryptCloseAlgorithmProvider(alg, 0);
            return ok;
        }
        struct Property {
            std::string name, type, subtype;
            size_t start = 0, sizePos = 0, value = 0, end = 0;
            uint32_t size = 0, index = 0;
        };
        bool stream(std::string_view data, size_t start, size_t end, std::vector<Property>& props) {
            size_t p = start;
            while (p < end) {
                Property prop;
                prop.start = p;
                if (!readUE(data, p, end, prop.name)) return false;
                if (prop.name == "None") return p == end;
                if (prop.name.empty() || !readUE(data, p, end, prop.type) || !room(p, 8, end)) return false;
                prop.sizePos = p;
                prop.size = get32(data, p);
                prop.index = get32(data, p + 4);
                p += 8;
                if (prop.size > INT32_MAX) return false;
                if (prop.type == "StructProperty" || prop.type == "ByteProperty") {
                    if (!readUE(data, p, end, prop.subtype)) return false;
                } else if (prop.type != "BoolProperty" && prop.type != "IntProperty" && prop.type != "QWordProperty" &&
                           prop.type != "FloatProperty" && prop.type != "StrProperty" && prop.type != "NameProperty" &&
                           prop.type != "ObjectProperty" && prop.type != "ArrayProperty")
                    return false;
                prop.value = p;
                size_t count = prop.type == "BoolProperty" ? 1 : prop.size;
                if ((prop.type == "BoolProperty" && prop.size != 0) || !room(p, count, end)) return false;
                p += count;
                prop.end = p;
                props.push_back(std::move(prop));
            }
            return false;
        }
        struct Object {
            std::string type;
            uint32_t offset;
            size_t offsetPos;
        };
        struct Save {
            Bytes data, footer;
            std::vector<Object> objects;
            size_t table = 0, selected = 0, objectEnd = 0;
            std::vector<Property> properties, camera;
            std::optional<Property> cameraProp;
        };
        bool inspectObject(Save& save, size_t index, std::vector<Property>& props, std::optional<Property>& camera, std::vector<Property>& nested) {
            size_t start = 20ull + save.objects[index].offset;
            size_t end = index + 1 < save.objects.size() ? 20ull + save.objects[index + 1].offset : save.table;
            if (!room(start, 4, end) || get32(save.data, start) != 0xffffffff || !stream(save.data, start + 4, end, props)) return false;
            for (const auto& p : props) {
                if (p.name == "Camera") {
                    if (camera || p.type != "StructProperty" || p.subtype != "ProfileCameraSettings" || p.index != 0) return false;
                    if (!stream(save.data, p.value, p.end, nested)) return false;
                    camera = p;
                }
            }
            return true;
        }
        bool decode(std::string_view encoded, Save& save) {
            if (encoded.size() < 24) return false;
            uint32_t length = get32(encoded, 0);
            if (!length || length % 16 || !room(8, length, encoded.size()) || crc(encoded.substr(8, length)) != get32(encoded, 4)) return false;
            save.footer.assign(encoded.substr(8ull + length));
            if (!crypt(encoded.substr(8, length), save.data, false) || save.data.size() < 28 || get32(save.data, 0) != 0xF005BA11 || get32(save.data, 4) != 0x7FFFFFFF) return false;
            uint32_t size = get32(save.data, 20);
            if (size < 4 || !room(20, size, save.data.size())) return false;
            save.table = 20ull + size;
            if (!room(save.table, 4, save.data.size())) return false;
            size_t p = save.table;
            uint32_t count = get32(save.data, p);
            p += 4;
            if (count > (save.data.size() - p) / 12) return false;
            for (uint32_t i = 0; i < count; ++i) {
                Object object;
                if (!readUE(save.data, p, save.data.size(), object.type) || !room(p, 8, save.data.size())) return false;
                object.offsetPos = p;
                object.offset = get32(save.data, p);
                p += 8;
                if (object.offset < 4 || 20ull + object.offset >= save.table || (!save.objects.empty() && object.offset <= save.objects.back().offset)) return false;
                save.objects.push_back(std::move(object));
            }
            size_t found = 0, populated = 0;
            for (size_t i = 0; i < save.objects.size(); ++i)
                if (save.objects[i].type == objectName) {
                    std::vector<Property> props, nested;
                    std::optional<Property> camera;
                    if (!inspectObject(save, i, props, camera, nested)) return false;
                    ++found;
                    if (camera) ++populated;
                    if ((camera && populated == 1) || (!camera && found == 1)) {
                        save.selected = i;
                        save.cameraProp = camera;
                        save.properties = std::move(props);
                        save.camera = std::move(nested);
                    }
                }
            if (populated > 1 || (!populated && found != 1)) return false;
            save.objectEnd = save.selected + 1 < save.objects.size() ? 20ull + save.objects[save.selected + 1].offset : save.table;
            return true;
        }
        bool extract(const Save& s, Json& values) {
            values = Json::object();
            for (const auto& p : s.camera)
                if (has(floats, p.name)) {
                    if (values.contains(p.name) || p.type != "FloatProperty" || p.size != 4 || p.index != 0) return false;
                    uint32_t bits = get32(s.data, p.value);
                    float value;
                    std::memcpy(&value, &bits, 4);
                    if (!std::isfinite(value)) return false;
                    values[p.name] = value;
                }
            for (const auto& p : s.properties) {
                if (has(bools, p.name)) {
                    if (values.contains(p.name) || p.type != "BoolProperty" || p.index != 0 || static_cast<unsigned char>(s.data[p.value]) > 1) return false;
                    values[p.name] = s.data[p.value] != 0;
                } else if (p.name == presetName) {
                    if (values.contains(p.name) || p.type != "ByteProperty" || p.subtype != "ECameraSettingsPreset" || p.index != 0) return false;
                    size_t pos = p.value;
                    std::string value;
                    if (!readUE(s.data, pos, p.end, value) || pos != p.end) return false;
                    values[p.name] = value;
                }
            }
            return true;
        }
        bool validValues(const Json& values) {
            if (!values.is_object()) return false;
            for (auto it = values.begin(); it != values.end(); ++it) {
                if (has(floats, it.key())) {
                    if (!it->is_number()) return false;
                    double n = it->get<double>();
                    if (!std::isfinite(n) || std::abs(n) > std::numeric_limits<float>::max()) return false;
                } else if (has(bools, it.key())) {
                    if (!it->is_boolean()) return false;
                } else if (it.key() == presetName) {
                    if (!it->is_string()) return false;
                    const auto& v = it->get_ref<const std::string&>();
                    constexpr std::string_view prefix = "CameraSettingsPreset_";
                    if (v.size() <= prefix.size() || v.size() > 128 || v.compare(0, prefix.size(), prefix) != 0 ||
                        !std::all_of(v.begin() + prefix.size(), v.end(), [](unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; })) return false;
                } else
                    return false;
            }
            return true;
        }
        bool parseJson(std::string_view input, Json& values) {
            Json j = Json::parse(input.begin(), input.end(), nullptr, false);
            if (!j.is_object() || j.size() != 2 || !j.contains("version") || !j["version"].is_number_integer() || j["version"] != 1 || !j.contains("camera")) return false;
            values = std::move(j["camera"]);
            return validValues(values);
        }
        Bytes makeProperty(std::string_view name, const Json& value) {
            Bytes out;
            appendUE(out, name);
            if (has(floats, name)) {
                appendUE(out, "FloatProperty");
                append32(out, 4);
                append32(out, 0);
                float f = value.get<float>();
                uint32_t bits;
                std::memcpy(&bits, &f, 4);
                append32(out, bits);
            } else if (has(bools, name)) {
                appendUE(out, "BoolProperty");
                append32(out, 0);
                append32(out, 0);
                out.push_back(value.get<bool>() ? 1 : 0);
            } else {
                appendUE(out, "ByteProperty");
                const auto& text = value.get_ref<const std::string&>();
                append32(out, static_cast<uint32_t>(text.size() + 5));
                append32(out, 0);
                appendUE(out, "ECameraSettingsPreset");
                appendUE(out, text);
            }
            return out;
        }
        Bytes rewriteStream(const Save& save, const std::vector<Property>& props, size_t begin, size_t end, const Json& values, bool nested) {
            Bytes out;
            size_t pos = begin;
            for (const auto& p : props) {
                out.append(save.data, pos, p.start - pos);
                bool allowed = nested ? has(floats, p.name) : (has(bools, p.name) || p.name == presetName);
                if (!allowed) out.append(save.data, p.start, p.end - p.start);
                pos = p.end;
            }
            for (auto it = values.begin(); it != values.end(); ++it) {
                if (nested ? has(floats, it.key()) : (has(bools, it.key()) || it.key() == presetName)) out += makeProperty(it.key(), it.value());
            }
            out.append(save.data, pos, end - pos);
            return out;
        }
        std::optional<std::string> apply(Save& save, const Json& values, std::string_view encodedSave) {
            Json old;
            if (!extract(save, old) || !validValues(old)) return std::nullopt;
            bool unchanged = old.size() == values.size();
            for (auto it = values.begin(); unchanged && it != values.end(); ++it) {
                if (!old.contains(it.key()))
                    unchanged = false;
                else if (has(floats, it.key()))
                    unchanged = old[it.key()].get<float>() == it->get<float>();
                else
                    unchanged = old[it.key()] == it.value();
            }
            if (unchanged) return std::string(encodedSave);
            Bytes replacement;
            if (save.cameraProp) {
                const auto& p = *save.cameraProp;
                Bytes body = rewriteStream(save, save.camera, p.value, p.end, values, true);
                if (body.size() > INT32_MAX) return std::nullopt;
                replacement.assign(save.data, p.start, p.value - p.start);
                put32(replacement, p.sizePos - p.start, static_cast<uint32_t>(body.size()));
                replacement += body;
            } else {
                bool need = false;
                for (auto name : floats)
                    if (values.contains(std::string(name))) need = true;
                if (need) {
                    Bytes body;
                    for (auto name : floats)
                        if (values.contains(std::string(name))) body += makeProperty(name, values[std::string(name)]);
                    appendUE(body, "None");
                    appendUE(replacement, "Camera");
                    appendUE(replacement, "StructProperty");
                    append32(replacement, static_cast<uint32_t>(body.size()));
                    append32(replacement, 0);
                    appendUE(replacement, "ProfileCameraSettings");
                    replacement += body;
                }
            }
            size_t objectStart = 20ull + save.objects[save.selected].offset + 4;
            Bytes object;
            size_t pos = objectStart;
            for (const auto& p : save.properties) {
                object.append(save.data, pos, p.start - pos);
                if (p.name == "Camera")
                    object += replacement;
                else if (!has(bools, p.name) && p.name != presetName)
                    object.append(save.data, p.start, p.end - p.start);
                pos = p.end;
            }
            if (!save.cameraProp) object += replacement;
            for (auto it = values.begin(); it != values.end(); ++it)
                if (has(bools, it.key()) || it.key() == presetName) object += makeProperty(it.key(), it.value());
            object.append(save.data, pos, save.objectEnd - pos);
            int64_t delta = int64_t(object.size()) - int64_t(save.objectEnd - objectStart);
            int64_t newSize = int64_t(get32(save.data, 20)) + delta;
            if (newSize < 4 || newSize > INT32_MAX) return std::nullopt;
            for (size_t i = save.selected + 1; i < save.objects.size(); ++i) {
                int64_t offset = int64_t(save.objects[i].offset) + delta;
                if (offset < 4 || offset > UINT32_MAX) return std::nullopt;
                put32(save.data, save.objects[i].offsetPos, static_cast<uint32_t>(offset));
            }
            put32(save.data, 20, static_cast<uint32_t>(newSize));
            save.data.replace(objectStart, save.objectEnd - objectStart, object);
            if (save.data.size() > ULONG_MAX - 15) return std::nullopt;
            save.data.resize((save.data.size() + 15) & ~size_t(15), '\0');
            Bytes encrypted;
            if (!crypt(save.data, encrypted, true)) return std::nullopt;
            Bytes result;
            append32(result, static_cast<uint32_t>(encrypted.size()));
            append32(result, crc(encrypted));
            result += encrypted;
            result += save.footer;
            return result;
        }
    }
    std::optional<std::string> ExportPreset(std::string_view encodedSave) {
        Save save;
        Json values;
        if (!decode(encodedSave, save) || !extract(save, values) || !validValues(values)) return std::nullopt;
        return Json{{"version", 1}, {"camera", values}}.dump(2);
    }
    bool IsValidPreset(std::string_view presetJson) {
        Json values;
        return parseJson(presetJson, values);
    }
    std::optional<std::string> ApplyPreset(std::string_view encodedSave, std::string_view presetJson) {
        Json values;
        Save save;
        if (!parseJson(presetJson, values) || !decode(encodedSave, save)) return std::nullopt;
        return apply(save, values, encodedSave);
    }
}
