// Included by UpdateTests.cpp after its package fixtures. Keys are generated in
// memory for each test; no production trust root or private key is modified.
#pragma once

#include <string_view>

namespace
{
struct TestSigningKey
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    std::string blobHex;
    TrustedUpdateKey trusted;

    static std::string hex(const std::vector<unsigned char>& bytes)
    {
        std::string result;
        for (auto b : bytes)
        {
            result += "0123456789abcdef"[b >> 4];
            result += "0123456789abcdef"[b & 15];
        }
        return result;
    }

    TestSigningKey()
    {
        require(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0) >= 0, "test_key_failed");
        require(BCryptGenerateKeyPair(algorithm, &key, 2048, 0) >= 0 && BCryptFinalizeKeyPair(key, 0) >= 0, "test_key_failed");
        ULONG size = 0;
        require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, nullptr, 0, &size, 0) >= 0, "test_key_failed");
        std::vector<unsigned char> blob(size);
        require(BCryptExportKey(key, nullptr, BCRYPT_RSAPUBLIC_BLOB, blob.data(), size, &size, 0) >= 0, "test_key_failed");
        blobHex = hex(blob);
        trusted = {"ephemeral-test-only", blobHex};
    }

    ~TestSigningKey()
    {
        if (key)
            BCryptDestroyKey(key);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
    }

    UpdateTrust trust() const { return {&trusted, 1}; }

    std::string sign(const std::string& body) const
    {
        Sha256 hash;
        hash.append(body.data(), body.size());
        const auto wide = hash.finish();
        auto digest = decodeHex(std::string(wide.begin(), wide.end()));
        BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
        ULONG size = 0;
        require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), nullptr, 0, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        std::vector<unsigned char> signature(size);
        require(BCryptSignHash(key, &padding, digest.data(), static_cast<ULONG>(digest.size()), signature.data(), size, &size, BCRYPT_PAD_PKCS1) >= 0, "test_key_failed");
        return hex(signature);
    }
};

PayloadRef layoutFixture(const std::filesystem::path& root, const char* version)
{
    PayloadRef ref{juce::String(version) + "-abcdef", {}};
    const auto payload = root / L"versions" / ref.id.toWideCharPointer();
    std::filesystem::create_directories(payload);
    juce::Array<juce::var> files;
    const auto add = [&](const char* name, const std::string& bytes) {
        const auto path = payload / payloadRelative(name);
        std::filesystem::create_directories(path.parent_path());
        {
            FileOutput file(path);
            file.write(bytes.data(), bytes.size());
            file.flush();
        }
        juce::DynamicObject::Ptr item = new juce::DynamicObject;
        item->setProperty("path", name);
        item->setProperty("size", static_cast<juce::int64>(bytes.size()));
        item->setProperty("sha256", juce::String(fileDigest(path).c_str()));
        files.add(juce::var(item.get()));
    };
    for (const auto* name : {"LightHostModern.exe", "LightHostModernScanner.exe", "LightHostModernUpdateHelper.exe", "WinUI/x64/Release/LightHostModern.WinUI/LightHostModernWinUI.exe"})
        add(name, pe());
    const auto info = std::string("{\"name\":\"LightHostModern\",\"version\":\"") + version + "\",\"platform\":\"x64\"}";
    add("release-info.json", info);
    add("legacy-payload-files.json", "[]");
    add("THIRD-PARTY-NOTICES.txt", "Fixture notices");
    add("Licenses/JUCE.txt", "Fixture license");
    add("Licenses/nested/NOTICE.md", "Fixture notice");
    juce::DynamicObject::Ptr inventory = new juce::DynamicObject;
    inventory->setProperty("formatVersion", 1);
    inventory->setProperty("platform", "x64");
    inventory->setProperty("version", version);
    inventory->setProperty("files", files);
    durableJson(payload / L"payload-manifest.json", juce::var(inventory.get()));
    ref.inventoryHash = juce::String(fileDigest(payload / L"payload-manifest.json").c_str());
    juce::DynamicObject::Ptr layout = new juce::DynamicObject;
    layout->setProperty("formatVersion", 1);
    layout->setProperty("initial", ref.json());
    durableJson(root / L"portable-layout.json", juce::var(layout.get()));
    juce::File((root / L"release-info.json").c_str()).replaceWithText(info);
    juce::File((root / L"LightHostModern.exe").c_str()).replaceWithText("stable launcher");
    return ref;
}

std::filesystem::path signedZipFixture(TempScope& temps, const TestSigningKey& key, PayloadRef& candidate)
{
    const auto content = temps.directory();
    candidate = layoutFixture(content, "1.2.2");
    const auto operation = temps.directory();
    const auto path = operation / L"LightHostModern-v1.2.2-Portable.zip";
    juce::ZipFile::Builder builder;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(content))
        if (entry.is_regular_file())
            builder.addFile(juce::File(entry.path().c_str()), 6, juce::String(entry.path().lexically_relative(content).generic_wstring().c_str()));
    {
        juce::FileOutputStream output(juce::File(path.c_str()));
        REQUIRE(builder.writeToStream(output, nullptr));
        output.flush();
    }
    auto artifact = forFile(path);
    juce::DynamicObject::Ptr item = new juce::DynamicObject;
    item->setProperty("name", juce::String(artifact.name.c_str()));
    item->setProperty("size", static_cast<juce::int64>(artifact.bytes));
    item->setProperty("digest", juce::String(artifact.digest.c_str()));
    juce::DynamicObject::Ptr manifest = new juce::DynamicObject;
    manifest->setProperty("formatVersion", 1);
    manifest->setProperty("minimumLauncher", 1);
    manifest->setProperty("architecture", "x64");
    manifest->setProperty("version", "1.2.2");
    manifest->setProperty("keyId", "ephemeral-test-only");
    manifest->setProperty("portableInventorySha256", candidate.inventoryHash);
    manifest->setProperty("artifacts", juce::Array<juce::var>{juce::var(item.get())});
    const auto body = juce::JSON::toString(juce::var(manifest.get()), true).toStdString();
    juce::File((operation / L"update-manifest.json").c_str()).replaceWithText(body);
    juce::File((operation / L"update-manifest.sig").c_str()).replaceWithText(key.sign(body));
    return path;
}

std::vector<std::filesystem::path> retainedRepairs(const std::filesystem::path& root, const PayloadRef& payload)
{
    const auto prefix = L".lighthost-damaged-" + std::wstring(payload.id.toWideCharPointer()) + L"-";
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(root))
        if (entry.path().filename().wstring().rfind(prefix, 0) == 0)
            paths.push_back(entry.path());
    return paths;
}
}

TEST_CASE("Long staging paths preserve payload hashes and durable metadata without machine settings", "[update][portable]")
{
    TempScope temps;
    auto root = temps.directory();
    while (root.wstring().size() < 280)
        root /= L"long-portable-staging-segment";
    std::filesystem::create_directories(extendedFilePath(root));
    const auto file = root / L"payload.bin";
    {
        FileOutput output(file);
        output.write("payload", 7);
        output.flush();
    }
    noReparsePath(file);
    REQUIRE(readSmallFile(file) == "payload");
    Sha256 expected;
    expected.append("payload", 7);
    REQUIRE(fileDigest(file) == expected.finish());
    juce::DynamicObject::Ptr state = new juce::DynamicObject;
    state->setProperty("revision", 1);
    durableJson(root / L"state.json", juce::var(state.get()));
    state->setProperty("revision", 2);
    durableJson(root / L"state.json", juce::var(state.get()));
    REQUIRE(static_cast<int>(readObject(root / L"state.json")["revision"]) == 2);
}

TEST_CASE("Signed manifests reject altered bytes, unknown roots and forged keys", "[update][portable]")
{
    TestSigningKey key, other;
    const std::string text = "exact signed bytes";
    auto signature = key.sign(text);
    verifyManifestSignature(text, signature, key.trusted.id, &key.trusted, 1);
    expectError("signature_invalid", [&] { verifyManifestSignature(text + "!", signature, key.trusted.id, &key.trusted, 1); });
    expectError("signature_invalid", [&] { verifyManifestSignature(text, signature, other.trusted.id, &other.trusted, 1); });
    expectError("signature_untrusted", [&] { verifyManifestSignature(text, signature, key.trusted.id); });
}

TEST_CASE("Legacy portable requires explicit migration and cannot replace its only entry point", "[update][portable]")
{
    TempScope temps;
    const auto root = temps.directory();
    const auto package = zipFixture(temps.directory());
    juce::File((root / L"LightHostModern.exe").c_str()).replaceWithText("old host");
    PortableUpdate update;
    expectError("portable_migration_required", [&] { update.prepare(package, forFile(package), root); });
    REQUIRE(juce::File((root / L"LightHostModern.exe").c_str()).loadFileAsString() == "old host");
    for (const auto* name : {"../host.exe", "WinUI/CON.dll", "WinUI/sub/file. ", "WinUI/file:stream", "user-settings.json"})
        expectError("unsafe_update_path", [&] { PortableUpdate::safeRelative(name); });
    REQUIRE(!PortableUpdate::safeRelative("legacy-payload-files.json").empty());
    for (const auto* name : {"THIRD-PARTY-NOTICES.txt", "Licenses/JUCE.txt", "Licenses/nested/NOTICE.md"})
        REQUIRE(!PortableUpdate::safeRelative(name).empty());
    for (const auto* name : {"Licenses/runner.exe", "Licenses/nested/payload.dll", "Licenses/../README.md", "Licenses/nested/../../README.md", "Licenses/CON.txt", "Licenses/secret.key"})
        expectError("unsafe_update_path", [&] { PortableUpdate::safeRelative(name); });
}

TEST_CASE("Versioned update stages complete payload and never rewrites launcher or settings", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    juce::File((root / L"user-settings.json").c_str()).replaceWithText("keep");
    const auto orphan = root / L".lighthost-stage-00000000000000000000000000000000";
    const auto unrelated = root / L".lighthost-stage-11111111111111111111111111111111";
    std::filesystem::create_directory(orphan);
    std::filesystem::create_directory(unrelated);
    juce::File((orphan / L".lighthost-owned-stage").c_str()).replaceWithText("LightHostModern portable staging v1");
    juce::File((orphan / L"incomplete-download").c_str()).replaceWithText("partial");

    PortableStore store(root, key.trust());
    PortableUpdate update(key.trust());
    update.prepare(package, forFile(package), root);
    REQUIRE(!std::filesystem::exists(orphan));
    REQUIRE(std::filesystem::exists(unrelated));
    REQUIRE(store.load().confirmed.id == first.id);
    REQUIRE(store.load().candidate.empty());
    expectError("operation_conflict", [&] { auto other = store.lock(); });

    update.apply();
    REQUIRE(std::string_view(update.activationResult()) == "installing");
    auto state = store.load();
    REQUIRE(store.select(state).id == next.id);
    REQUIRE(state.confirmed.id == first.id);
    REQUIRE(readSmallFile(root / L"versions" / next.id.toWideCharPointer() / L"THIRD-PARTY-NOTICES.txt") == "Fixture notices");
    REQUIRE(readSmallFile(root / L"versions" / next.id.toWideCharPointer() / L"Licenses" / L"JUCE.txt") == "Fixture license");
    REQUIRE(juce::File((root / L"LightHostModern.exe").c_str()).loadFileAsString() == "stable launcher");
    REQUIRE(juce::File((root / L"user-settings.json").c_str()).loadFileAsString() == "keep");

    state.previous = state.confirmed;
    state.confirmed = state.candidate;
    state.candidate = {};
    store.save(state);
    REQUIRE(std::string_view(update.activationResult()) == "completed");

    // Matching only the filename would falsely confirm a different inventory.
    state.confirmed.inventoryHash = juce::String::repeatedString("0", 64);
    store.save(state);
    REQUIRE(std::string_view(update.activationResult()) == "portable_rolled_back");
}

TEST_CASE("Interrupted attempt and corrupt state slots fall back to a complete version", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    PortableStore store(root, key.trust());
    PortableUpdate update(key.trust());
    update.prepare(package, forFile(package), root);
    update.apply();
    auto state = store.load();
    state.launching = true;
    store.save(state);
    REQUIRE(std::string_view(update.activationResult()) == "installing");
    auto recovered = store.load();
    REQUIRE(store.select(recovered).id == first.id);
    REQUIRE(recovered.candidate.empty());
    REQUIRE(std::string_view(update.activationResult()) == "portable_rolled_back");

    juce::File((root / L"portable-state-0.json").c_str()).replaceWithText("{truncated");
    recovered = store.load();
    REQUIRE(store.select(recovered).id == first.id);

    juce::File((root / L"portable-state-1.json").c_str()).replaceWithText("{truncated");
    recovered = store.load();
    REQUIRE(store.select(recovered).id == first.id);
    REQUIRE(std::string_view(update.activationResult()) == "installing");
}

TEST_CASE("Tampered candidate, downgrade and failed descriptor write preserve confirmed payload", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    PortableStore store(root, key.trust());
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
        juce::File((root / L"versions" / next.id.toWideCharPointer() / L"LightHostModern.exe").c_str()).replaceWithText("tampered");
        expectError("package_invalid", [&] { update.apply(); });
    }
    auto state = store.load();
    REQUIRE(store.select(state).id == first.id);
    expectError("downgrade_refused", [&] { store.activate(first); });
    state.sequence = 0;
    store.save(state);
    store.save(state);
    {
        FileInput locked(root / L"portable-state-0.json");
        state.sequence = 1;
        expectError("storage_failed", [&] { store.save(state); });
    }
    auto unchanged = store.load();
    REQUIRE(store.select(unchanged).id == first.id);
}

TEST_CASE("Cancellation does not select or overwrite any payload", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    {
        PortableUpdate update(key.trust());
        expectError("cancelled", [&] { update.prepare(package, forFile(package), root, [] { return true; }); });
    }
    PortableStore store(root, key.trust());
    auto state = store.load();
    REQUIRE(store.select(state).id == first.id);
}

TEST_CASE("A signed retry repairs a damaged inactive payload after rollback", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    const auto target = root / L"versions" / next.id.toWideCharPointer();
    PortableStore store(root, key.trust());
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
        update.apply();
    }
    auto failed = store.load();
    failed.launching = true;
    store.save(failed);
    juce::File((target / L"LightHostModern.exe").c_str()).replaceWithText("damaged");
    juce::File((target / L"kept-user-data.txt").c_str()).replaceWithText("keep");
    auto recovered = store.load();
    REQUIRE(store.select(recovered).id == first.id);

    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
    }
    REQUIRE(store.valid(next));
    REQUIRE(store.load().candidate.empty());
    REQUIRE(store.load().confirmed.id == first.id);

    auto retained = retainedRepairs(root, next);
    REQUIRE(retained.size() == 1);
    const auto quarantine = retained.front();
    REQUIRE(readSmallFile(quarantine / L"kept-user-data.txt") == "keep");
    REQUIRE(readSmallFile(quarantine / L"LightHostModern.exe") == "damaged");

    const auto repairedHost = target / L"LightHostModern.exe";
    juce::File(repairedHost.c_str()).replaceWithText("damaged again");
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
    }
    retained = retainedRepairs(root, next);
    REQUIRE(retained.size() == 2);
    REQUIRE(store.valid(next));
    const auto newerQuarantine = retained[retained.front() == quarantine ? 1 : 0];
    REQUIRE(readSmallFile(newerQuarantine / L"LightHostModern.exe") == "damaged again");

    std::filesystem::last_write_time(repairedHost, std::filesystem::last_write_time(repairedHost) - std::chrono::hours(24));
    const auto repairedTime = std::filesystem::last_write_time(repairedHost);
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
        update.apply();
    }
    auto active = store.load();
    REQUIRE(store.select(active).id == next.id);
    REQUIRE(store.valid(first));
    REQUIRE(readSmallFile(quarantine / L"kept-user-data.txt") == "keep");
    REQUIRE(retainedRepairs(root, next).size() == 2);
    REQUIRE(std::filesystem::last_write_time(repairedHost) == repairedTime);
}

TEST_CASE("Repair protects selected descriptors and a leased payload", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    const auto target = root / L"versions" / next.id.toWideCharPointer();
    PortableStore store(root, key.trust());
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
    }
    juce::File((target / L"LightHostModern.exe").c_str()).replaceWithText("damaged");
    const auto reject = [&] {
        PortableUpdate update(key.trust());
        expectError("operation_conflict", [&] { update.prepare(package, forFile(package), root); });
        expectError("package_incomplete", [&] { update.apply(); });
        REQUIRE(readSmallFile(target / L"LightHostModern.exe") == "damaged");
    };
    {
        FileInput held(target / L"payload-manifest.json");
        reject();
    }
    auto state = store.load();
    store.save(state);
    {
        const auto slot = root / L"portable-state-1.json";
        Handle unreadable(CreateFileW(slot.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        REQUIRE(bool(unreadable));
        PortableUpdate update(key.trust());
        expectError("package_unavailable", [&] { update.prepare(package, forFile(package), root); });
        REQUIRE(readSmallFile(target / L"LightHostModern.exe") == "damaged");
    }
    state.candidate = next;
    store.save(state);
    reject();
    state.confirmed = next;
    state.candidate = {};
    store.save(state);
    reject();
    state.confirmed = first;
    state.previous = next;
    store.save(state);
    reject();
    state.previous = {};
    store.save(state);
    reject(); // Still the fallback slot's previous release.
    REQUIRE(store.valid(first));
}

TEST_CASE("Cancelled or interrupted repair keeps the confirmed release launchable", "[update][portable]")
{
    TempScope temps;
    TestSigningKey key;
    PayloadRef next;
    const auto package = signedZipFixture(temps, key, next);
    const auto root = temps.directory();
    const auto first = layoutFixture(root, "1.2.1");
    const auto target = root / L"versions" / next.id.toWideCharPointer();
    PortableStore store(root, key.trust());
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
    }
    juce::File((target / L"LightHostModern.exe").c_str()).replaceWithText("damaged");
    {
        PortableUpdate update(key.trust());
        expectError("cancelled", [&] {
            update.prepare(package, forFile(package), root, [&] { return !retainedRepairs(root, next).empty(); });
        });
        expectError("package_incomplete", [&] { update.apply(); });
    }
    REQUIRE(retainedRepairs(root, next).empty());
    REQUIRE(readSmallFile(target / L"LightHostModern.exe") == "damaged");
    {
        PortableUpdate update(key.trust());
        expectError("storage_failed", [&] {
            update.prepare(package, forFile(package), root, [&] {
                if (!retainedRepairs(root, next).empty())
                    std::filesystem::create_directory(target);
                return false;
            });
        });
    }
    const auto retained = retainedRepairs(root, next);
    REQUIRE(retained.size() == 1);
    const auto quarantine = retained.front();
    REQUIRE(std::filesystem::is_empty(target));
    REQUIRE(readSmallFile(quarantine / L"LightHostModern.exe") == "damaged");
    // After process interruption the next run can likewise encounter a
    // retained quarantine and no destination directory.
    std::filesystem::remove(target);
    auto state = store.load();
    REQUIRE(store.select(state).id == first.id);
    REQUIRE(store.valid(first));
    {
        PortableUpdate update(key.trust());
        update.prepare(package, forFile(package), root);
        update.apply();
    }
    REQUIRE(store.valid(next));
    REQUIRE(store.load().confirmed.id == first.id);
    REQUIRE(readSmallFile(quarantine / L"LightHostModern.exe") == "damaged");
}
