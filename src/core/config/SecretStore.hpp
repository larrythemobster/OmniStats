#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

class SecretStore {
  public:
    struct CryptResult {
        bool success = false;
        std::string value;
        unsigned long errorCode = 0;
    };

    struct DecryptResult {
        bool success = false;
        std::string value;
        bool needsReencryption = false;
        unsigned long errorCode = 0;
    };

    // unsigned long is DWORD's type, without pulling <windows.h> into every includer.
    using CryptFunction = std::function<bool(const std::string&, std::string&, unsigned long&)>;

    explicit SecretStore(CryptFunction protect = {}, CryptFunction unprotect = {});

    static std::string StringToHex(std::string_view input);
    static bool IsHexString(std::string_view s);
    static std::string HexToString(std::string_view input);
    static bool HasDpapiSignature(std::string_view bytes);

    CryptResult EncryptSecret(const std::string& plainText) const;
    DecryptResult DecryptSecret(const std::string& raw) const;

    void LoadSecretField(const std::string& fieldName, const std::string& rawValue,
                         std::string& targetValue, bool& outNeedsLegacyMigration,
                         bool& outCredentialsDecryptionFailed);

    void SaveSecretField(const std::string& fieldName, const std::string& currentPlainVal,
                         std::string& outDiskValue);

    // A failed atomic replace must not change which ciphertext a later save preserves.
    class SaveBatch {
      public:
        explicit SaveBatch(SecretStore& store) : m_store(store) {
            store.m_batch = this;
        }
        SaveBatch(const SaveBatch&) = delete;
        SaveBatch& operator=(const SaveBatch&) = delete;
        ~SaveBatch() {
            m_store.m_batch = nullptr;
        }
        bool Commit();

      private:
        friend class SecretStore;
        struct Change {
            std::string key;
            std::string plain;
            std::string cipher;
        };
        SecretStore& m_store;
        std::vector<Change> m_changes;
        bool m_complete = true;
    };

    bool MigrateLegacySecrets(const std::vector<std::pair<std::string, std::string>>& secretsToMigrate);

    void Reset();

  private:
    CryptFunction m_protect;
    CryptFunction m_unprotect;
    SaveBatch* m_batch = nullptr;
    void CacheSecret(const std::string& key, std::string plain, std::string cipher);
    std::unordered_map<std::string, std::string> m_savedCiphertexts;
    std::unordered_map<std::string, std::string> m_encryptedPlaintexts;
};
