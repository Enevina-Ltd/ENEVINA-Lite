#pragma once

class WebServer;

void cottage_cn105_enrollment_routes(WebServer& web);
bool cottage_cn105_peer_matches(const char* url);
