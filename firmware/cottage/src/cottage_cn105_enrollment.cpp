#ifndef COTTAGE_BENCH_MODE
#include <WebServer.h>
#include <esp_netif.h>
#include <lwip/etharp.h>
#include <lwip/priv/tcpip_priv.h>
#include <cJSON.h>
#include <memory>
#include "cottage_cn105_enrollment.hpp"
#include "cottage_air_service.hpp"
#include "cottage_local_http.hpp"
#include "cottage_network_budget.hpp"
#include "cottage_site_settings.hpp"
#include "cottage_wifi.hpp"
#include "cottage/mitsubishi_climate_command.hpp"
#include "cottage/cn105_gateway_request.hpp"
#include "cottage/url_guard.hpp"
#include "cottage/pump_enrollment.hpp"

namespace {
using namespace enevina::cottage;

constexpr char climate_path[]="/climate/Mitsubishi%20Electric%20MSZ-FD25VA?detail=all";
struct ArpLookup {
    tcpip_api_call_data call{};
    uint8_t interface_index=0;
    ip4_addr_t ip{};
    uint8_t mac[6]{};
};
err_t lookup_arp(tcpip_api_call_data* call) {
    auto& lookup=*reinterpret_cast<ArpLookup*>(call);
    eth_addr* mac=nullptr;
    const ip4_addr_t* ip=nullptr;
    const auto interface=netif_get_by_index(lookup.interface_index);
    if(!interface || etharp_find_addr(interface,&lookup.ip,&mac,&ip)<0 || !mac)return ERR_VAL;
    std::memcpy(lookup.mac,mac->addr,sizeof(lookup.mac));
    return ERR_OK;
}
bool peer_mac(IPAddress ip,uint8_t (&mac)[6]) {
    const auto station=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(!station)return false;
    ArpLookup lookup{};
    const int index=esp_netif_get_netif_impl_index(station);
    if(index<=0 || index>255)return false;
    lookup.interface_index=static_cast<uint8_t>(index);
    lookup.ip.addr=static_cast<uint32_t>(ip);
    if(tcpip_api_call(lookup_arp,&lookup.call)!=ERR_OK)return false;
    std::memcpy(mac,lookup.mac,sizeof(mac));
    return true;
}
bool address(const String& url,IPAddress& ip,String* endpoint=nullptr) {
    if(!valid_cn105_events_url(url.c_str()))return false;
    const auto authority=url.substring(7,url.length()-7);
    const int colon=authority.indexOf(':');
    const auto host=colon<0?authority:authority.substring(0,colon);
    if(!ip.fromString(host) && !WiFi.hostByName(host.c_str(),ip))return false;
    if(!local_http_peer(ip.toString().c_str(),ip))return false;
    if(endpoint) {
        *endpoint=String("http://")+ip.toString();
        if(colon>=0)*endpoint+=authority.substring(colon);
        *endpoint+="/events";
    }
    return true;
}

struct Draft {
    String endpoint;
    uint64_t unit=0;
    uint32_t id=0,received=0,wifi=0,generation=0;
} draft;
uint32_t next_draft=0;

bool authorized(WebServer& web) {
    if(!cottage_wifi_require_home_lan(web))return false;
    if(c23_authorize_local_setting(web.arg("token").c_str()))return true;
    web.send(403,"application/json",R"({"error":"TOKEN"})");
    return false;
}
void test(WebServer& web) {
    draft={};
    const auto wifi=cottage_wifi_link_generation();
    const auto generation=site_settings_endpoint_generation();
    const auto current=[&](){
        return WiFi.status()==WL_CONNECTED && wifi==cottage_wifi_link_generation() &&
            generation==site_settings_endpoint_generation();
    };
    String endpoint;
    IPAddress ip;
    enevina_firmware::NetworkBudgetLease lease(0,64*1024,16*1024);
    if(!lease.held() || !current() || !address(web.arg("url"),ip,&endpoint)) {
        web.send(409,"application/json",R"({"error":"CONNECTION"})");
        return;
    }
    WiFiClient client;
    HTTPClient request;
    const char* headers[]={"Transfer-Encoding"};
    request.collectHeaders(headers,1);
    request.setConnectTimeout(1100);
    request.setTimeout(1500);
    request.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    request.addHeader("Cache-Control","no-cache");
    String url=endpoint.substring(0,endpoint.length()-7)+climate_path;
    if(!request.begin(client,url)) {
        web.send(409,"application/json",R"({"error":"CONNECTION"})");
        return;
    }
    const auto body=bounded_http_body(request,request.GET(),1800,current);
    request.end();
    std::unique_ptr<cJSON,decltype(&cJSON_Delete)> doc(
        body?cJSON_ParseWithOpts(body->c_str(),nullptr,true):nullptr,cJSON_Delete);
    const char* id=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc.get(),"id"));
    const char* mode=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc.get(),"mode"));
    const auto* target=cJSON_GetObjectItemCaseSensitive(doc.get(),"target_temperature");
    const bool target_known=cJSON_IsNumber(target) && mitsubishi_valid_setpoint(target->valuedouble);
    uint8_t mac[6]{};
    const auto requested=cn105_gateway_mode(mode);
    if(!current() || !id || std::strcmp(id,"climate/Mitsubishi Electric MSZ-FD25VA") ||
       requested==enevina::PumpRoomMode::Unknown ||
       (requested==enevina::PumpRoomMode::Heat && !target_known) || !peer_mac(ip,mac)) {
        web.send(409,"application/json",R"({"error":"BRIDGE_READ"})");
        return;
    }
    if(++next_draft==0)++next_draft;
    draft={endpoint,pump_unit_identity(mac,sizeof(mac)),next_draft,millis(),wifi,generation};
    char device[18]{};
    snprintf(device,sizeof(device),"%02X:%02X:%02X:%02X:%02X:%02X",
        mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
    std::unique_ptr<cJSON,decltype(&cJSON_Delete)> result(cJSON_CreateObject(),cJSON_Delete);
    if(!result) {web.send(503,"application/json","{}");return;}
    cJSON_AddNumberToObject(result.get(),"draft_id",draft.id);
    cJSON_AddStringToObject(result.get(),"device",device);
    cJSON_AddStringToObject(result.get(),"mode",mode);
    if(target_known)cJSON_AddNumberToObject(result.get(),"target_c",target->valuedouble);
    cJSON_AddBoolToObject(result.get(),"indoor_verified",false);
    cJSON_AddBoolToObject(result.get(),"heating_commands",true);
    char* json=cJSON_PrintUnformatted(result.get());
    web.send_P(json?200:503,"application/json",json?json:"{}");
    cJSON_free(json);
}
} // namespace

bool cottage_cn105_peer_matches(const char* url) {
    const auto unit=site_pump_unit();
    if(!unit)return true; // legacy pilot, without an enrolled MAC
    IPAddress ip;
    uint8_t mac[6]{};
    return address(String(url),ip) && peer_mac(ip,mac) &&
        unit==pump_unit_identity(mac,sizeof(mac));
}

void cottage_cn105_enrollment_routes(WebServer& web) {
    web.on("/api/cn105-bridge/identify",HTTP_POST,[&web](){
        if(authorized(web))test(web);
    });
    web.on("/api/cn105-bridge/commit",HTTP_POST,[&web](){
        if(!authorized(web))return;
        const bool matched=draft.id && web.arg("draft_id")==String(draft.id) &&
            draft.wifi==cottage_wifi_link_generation() &&
            draft.generation==site_settings_endpoint_generation() &&
            WiFi.status()==WL_CONNECTED && millis()-draft.received<=90000;
        const bool saved=matched && site_confirm_pump("mitsubishi_cn105_esphome",draft.unit,
            nullptr,0,false,draft.endpoint.c_str());
        if(saved)draft={};
        web.send(saved?200:409,"application/json",saved?
            R"({"saved":true})":R"({"error":"PUMP_CONFIRM_FAILED"})");
    });
}
#endif
