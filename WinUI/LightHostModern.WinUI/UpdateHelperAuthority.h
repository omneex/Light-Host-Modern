#pragma once
#include "HostTransport.h"
#include "../../Source/UpdateIdentity.h"
#include "../../Source/UpdateSignature.h"

namespace lightHostModern::update
{
inline std::wstring trustedHelperDigest(const UpdatePaths& paths)
{
    PinnedUpdateFile helper(paths.helper);
    const auto digest = helper.sha256();
    if (paths.distribution == Distribution::installed) return digest;

    const auto folder = paths.host.parent_path();
    const auto inventoryPath = folder / L"payload-manifest.json";
    PinnedUpdateFile inventoryFile(inventoryPath);
    const auto inventoryDigest = inventoryFile.sha256();
    const auto inventory = ipc::parseObject(readSmallFile(inventoryPath));
    require(inventory.GetNamedNumber(L"formatVersion", 0) == 1
        && inventory.GetNamedString(L"platform", L"") == L"x64", "helper_identity_mismatch");
    const auto layoutPath = paths.portableRoot / L"portable-layout.json";
    PinnedUpdateFile layoutFile(layoutPath);
    const auto layout = ipc::parseObject(readSmallFile(layoutPath));
    require(layout.GetNamedNumber(L"formatVersion", 0) == 1, "helper_identity_mismatch");
    const auto initial = layout.GetNamedObject(L"initial");
    if (initial.GetNamedString(L"id", L"") == folder.filename().wstring())
        require(normalizedDigest(std::wstring(initial.GetNamedString(L"inventoryHash"))) == inventoryDigest,
            "helper_identity_mismatch");
    else
    {
        const auto manifestPath = folder / L".update-manifest.json", signaturePath = folder / L".update-manifest.sig";
        PinnedUpdateFile manifestFile(manifestPath), signatureFile(signaturePath);
        const auto body = readSmallFile(manifestPath);
        const auto manifest = ipc::parseObject(body);
        auto signature = readSmallFile(signaturePath, 16384);
        const auto first = signature.find_first_not_of(" \t\r\n");
        require(first != std::string::npos, "signature_invalid");
        signature = signature.substr(first, signature.find_last_not_of(" \t\r\n") - first + 1);
        verifyManifestSignature(body, signature,
            winrt::to_string(manifest.GetNamedString(L"keyId")));
        require(normalizedDigest(std::wstring(manifest.GetNamedString(L"portableInventorySha256"))) == inventoryDigest,
            "helper_identity_mismatch");
    }
    bool found = false;
    for (const auto& value : inventory.GetNamedArray(L"files"))
    {
        const auto file = value.GetObject();
        if (file.GetNamedString(L"path", L"") != L"LightHostModernUpdateHelper.exe") continue;
        require(!found && normalizedDigest(std::wstring(file.GetNamedString(L"sha256"))) == digest,
            "helper_identity_mismatch");
        found = true;
    }
    require(found, "helper_identity_mismatch");
    return digest;
}
}
