// SPDX-License-Identifier: GPL-2.0-or-later
#include "users.h"

#include <switch.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "fepor/rt.h"

namespace fepor_nx {
namespace {
std::string g_name;

bool find_user(AccountUid& uid) {
    if (R_SUCCEEDED(accountGetPreselectedUser(&uid)) && accountUidIsValid(&uid)) return true;
    AccountUid all[ACC_USER_LIST_SIZE]{};
    s32 count = 0;
    if (R_FAILED(accountListAllUsers(all, ACC_USER_LIST_SIZE, &count)) || count < 1) return false;
    if (count == 1) {
        uid = all[0];
        return true;
    }
    PselUserSelectionSettings settings{};
    const Result r = pselShowUserSelector(&uid, &settings);
    return R_SUCCEEDED(r) && accountUidIsValid(&uid);
}

void read_name(AccountUid uid) {
    AccountProfile profile;
    AccountProfileBase base{};
    if (R_FAILED(accountGetProfile(&profile, uid))) return;
    if (R_SUCCEEDED(accountProfileGet(&profile, nullptr, &base))) {
        g_name.assign(base.nickname, std::find(base.nickname, std::end(base.nickname), 0));
        if (std::any_of(g_name.begin(), g_name.end(), [](char c) { return c < 32 || c > 126; })) g_name.clear();
    }
    accountProfileClose(&profile);
}
}  // namespace

const std::string& user_name() { return g_name; }

std::string choose_user(const std::string& saves) {
    if (R_FAILED(accountInitialize(AccountServiceType_Application))) return saves;
    AccountUid uid{};
    const bool found = find_user(uid);
    if (found) read_name(uid);
    accountExit();
    if (!found) {
        fepor::rt::log_printf("boot: no user chosen, the shared saves are used\n");
        return saves;
    }
    char id[40];
    std::snprintf(id, sizeof id, "%016llx%016llx", (unsigned long long)uid.uid[1], (unsigned long long)uid.uid[0]);
    const std::string owner = saves + "/owner.txt";
    char first[40] = {};
    if (FILE* f = std::fopen(owner.c_str(), "r")) {
        if (std::fscanf(f, "%39s", first) != 1) first[0] = 0;
        std::fclose(f);
    }
    if (!first[0]) {
        if (FILE* f = std::fopen(owner.c_str(), "w")) {
            std::fprintf(f, "%s\n", id);
            std::fclose(f);
        }
        return saves;
    }
    return std::strcmp(first, id) ? saves + "/user-" + id : saves;
}
}  // namespace fepor_nx
