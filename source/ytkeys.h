#pragma once
#include <string>

// YouTube's keys: YouTube's InnerTube key (asking for a video's links when not signed in) and its TV sign-in's
// client ID and secret. Search and browsing need no key.
namespace ytkeys {

bool ready();               // the keys are here
std::string key();
std::string clientId();
std::string clientSecret();

void downloadStart();       // in the background
int downloadState();        // 0 not asked, 1 downloading, 2 done, 3 failed (see error())
std::string error();

}  // namespace ytkeys
