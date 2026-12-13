// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Cross-integrity session IPC security descriptors and SYNCHRONIZE-only host-process ACEs
// (common/ipc/session_ipc_security.{h,cpp}).

#include <gtest/gtest.h>

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "common/ipc/elevation_windows.h"
#include "common/ipc/selector_policy_mapping.h"
#include "common/ipc/session_ipc_security.h"

namespace {

namespace ipc_sec = ce::session_ipc_security;

bool HasMediumNoWriteUpLabel(HANDLE object) {
    PACL sacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD status = GetSecurityInfo(object, SE_KERNEL_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                                         nullptr, &sacl, &descriptor);
    if (status != ERROR_SUCCESS)
        return false;
    bool matched = false;
    if (sacl) {
        ACL_SIZE_INFORMATION info{};
        if (GetAclInformation(sacl, &info, sizeof(info), AclSizeInformation)) {
            PSID mediumSid = nullptr;
            if (ConvertStringSidToSidW(L"S-1-16-8192", &mediumSid) && mediumSid) {
                for (DWORD i = 0; i < info.AceCount; ++i) {
                    void* rawAce = nullptr;
                    if (!GetAce(sacl, i, &rawAce) || !rawAce)
                        continue;
                    const auto* header = static_cast<const ACE_HEADER*>(rawAce);
                    if (header->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE)
                        continue;
                    const auto* label = static_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(rawAce);
                    PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&label->SidStart));
                    if (EqualSid(aceSid, mediumSid) && (label->Mask & SYSTEM_MANDATORY_LABEL_NO_WRITE_UP) != 0) {
                        matched = true;
                        break;
                    }
                }
                LocalFree(mediumSid);
            }
        }
    }
    if (descriptor)
        LocalFree(descriptor);
    return matched;
}

bool FindAllowedAceMask(HANDLE object, const std::wstring& sidText, ACCESS_MASK* outMask) {
    if (outMask)
        *outMask = 0;
    PSID targetSid = nullptr;
    if (!ConvertStringSidToSidW(sidText.c_str(), &targetSid) || !targetSid)
        return false;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD status = GetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                         nullptr, &descriptor);
    bool found = false;
    if (status == ERROR_SUCCESS && dacl) {
        ACL_SIZE_INFORMATION info{};
        if (GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            for (DWORD i = 0; i < info.AceCount; ++i) {
                void* rawAce = nullptr;
                if (!GetAce(dacl, i, &rawAce) || !rawAce)
                    continue;
                const auto* header = static_cast<const ACE_HEADER*>(rawAce);
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
                    continue;
                const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
                PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowed->SidStart));
                if (EqualSid(aceSid, targetSid)) {
                    if (outMask)
                        *outMask |= allowed->Mask;
                    found = true;
                }
            }
        }
    }
    if (descriptor)
        LocalFree(descriptor);
    LocalFree(targetSid);
    return found;
}

}  // namespace

TEST(SessionIpcSecurityTest, ValidatesSidSyntaxAndRejectsSddlInjection) {
    EXPECT_TRUE(ipc_sec::IsValidSidString(L"S-1-5-21-1000-2000-3000-1001"));
    EXPECT_TRUE(ipc_sec::IsValidSidString(L"s-1-5-18"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L""));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"S-1-"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"S-1-5-"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"S-1--5"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"S-2-5-18"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"S-1-5-21-1)(A;;GA;;;WD"));
    EXPECT_FALSE(ipc_sec::IsValidSidString(L"WD"));
}

TEST(SessionIpcSecurityTest, BuildsProtectedDaclWithMediumMandatoryLabel) {
    const std::wstring owner = L"S-1-5-21-111-222-333-1001";
    const std::wstring other = L"S-1-5-21-111-222-333-1002";

    EXPECT_EQ(ipc_sec::BuildSessionIpcSddl(owner),
              L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;S-1-5-21-111-222-333-1001)S:(ML;;NW;;;ME)");
    EXPECT_EQ(ipc_sec::BuildSessionIpcSddl(owner, L"s-1-5-21-111-222-333-1001"),
              L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;S-1-5-21-111-222-333-1001)S:(ML;;NW;;;ME)")
        << "identical owner and desktop SIDs must not emit duplicate ACEs";
    EXPECT_EQ(ipc_sec::BuildSessionIpcSddl(owner, other),
              L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;S-1-5-21-111-222-333-1001)"
              L"(A;;GA;;;S-1-5-21-111-222-333-1002)S:(ML;;NW;;;ME)")
        << "alternate-account elevation must grant both elevated owner and desktop user";

    EXPECT_TRUE(ipc_sec::BuildSessionIpcSddl(L"").empty());
    EXPECT_TRUE(ipc_sec::BuildSessionIpcSddl(L"invalid").empty());
    EXPECT_TRUE(ipc_sec::BuildSessionIpcSddl(owner, L"S-1-5-1)(A;;GA;;;WD").empty());
}

TEST(SessionIpcSecurityTest, FileMappingAndEventCarryOwnerAceAndMediumLabel) {
    const std::wstring ownerSid = ce::elevation::ProcessUserSid(GetCurrentProcess());
    ASSERT_FALSE(ownerSid.empty());

    ipc_sec::SessionIpcSecurity security(ownerSid);
    ASSERT_NE(security.Get(), nullptr);

    ce::elevation::Handle mapping(
        CreateFileMappingW(INVALID_HANDLE_VALUE, security.Get(), PAGE_READWRITE, 0, 4096, nullptr));
    ASSERT_TRUE(mapping);
    EXPECT_TRUE(HasMediumNoWriteUpLabel(mapping.Get()));
    ACCESS_MASK mappingMask = 0;
    EXPECT_TRUE(FindAllowedAceMask(mapping.Get(), ownerSid, &mappingMask));
    EXPECT_EQ(mappingMask & FILE_MAP_ALL_ACCESS, FILE_MAP_ALL_ACCESS);

    ce::elevation::Handle event(CreateEventW(security.Get(), TRUE, FALSE, nullptr));
    ASSERT_TRUE(event);
    EXPECT_TRUE(HasMediumNoWriteUpLabel(event.Get()));
    ACCESS_MASK eventMask = 0;
    EXPECT_TRUE(FindAllowedAceMask(event.Get(), ownerSid, &eventMask));
    EXPECT_EQ(eventMask & (SYNCHRONIZE | EVENT_MODIFY_STATE), SYNCHRONIZE | EVENT_MODIFY_STATE);

    ce::selector_policy::Publisher publisher;
    std::atomic<uint32_t> generation{0};
    ASSERT_TRUE(publisher.Publish(GetCurrentProcessId(), {"game.exe"}, generation, security.Get()));
    bool readBack = false;
    EXPECT_TRUE(ce::selector_policy::Read(GetCurrentProcessId(), generation, [&](std::string_view list) {
        readBack = list.find("game.exe") != std::string_view::npos;
    }));
    EXPECT_TRUE(readBack);
    publisher.Reset(generation);
}

TEST(SessionIpcSecurityTest, GrantSynchronizeAddsOnlySynchronizeRightToKernelObject) {
    const std::wstring ownerSid = ce::elevation::ProcessUserSid(GetCurrentProcess());
    ASSERT_FALSE(ownerSid.empty());

    // Start from a protected DACL granting only the current user so the added SID (Authenticated Users,
    // S-1-5-11, distinct from ownerSid) starts with no ACE at all.
    ce::elevation::Security initial(L"D:P(A;;GA;;;" + ownerSid + L")");
    ASSERT_NE(initial.Get(), nullptr);
    ce::elevation::Handle event(CreateEventW(initial.Get(), TRUE, FALSE, nullptr));
    ASSERT_TRUE(event);

    const std::wstring peerSid = L"S-1-5-11";
    ACCESS_MASK beforeMask = 0;
    ASSERT_FALSE(FindAllowedAceMask(event.Get(), peerSid, &beforeMask));

    ASSERT_EQ(ipc_sec::GrantKernelObjectSynchronizeForSids(event.Get(), {peerSid}), ERROR_SUCCESS);

    ACCESS_MASK afterMask = 0;
    ASSERT_TRUE(FindAllowedAceMask(event.Get(), peerSid, &afterMask));
    EXPECT_EQ(afterMask, static_cast<ACCESS_MASK>(SYNCHRONIZE))
        << "host process wait access must grant SYNCHRONIZE only and never mutation/termination rights";

    EXPECT_EQ(ipc_sec::GrantKernelObjectSynchronizeForSids(nullptr, {peerSid}), ERROR_INVALID_PARAMETER);
    EXPECT_EQ(ipc_sec::GrantKernelObjectSynchronizeForSids(event.Get(), {}), ERROR_INVALID_PARAMETER);
    EXPECT_EQ(ipc_sec::GrantKernelObjectSynchronizeForSids(event.Get(), {L"bad-sid"}), ERROR_INVALID_SID);
}
