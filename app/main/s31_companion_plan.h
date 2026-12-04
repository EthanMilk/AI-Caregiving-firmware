#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include <cJSON.h>
#include <esp_timer.h>
#include <psa/crypto.h>
#include "settings.h"

// Access the installed program only on the application task. It contains no report or transcript.
namespace s31_plan {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
inline std::string Field(const cJSON* root, const char* name) {
    const auto* v = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}
inline int Integer(const cJSON* root, const char* name, int low, int high, int invalid) {
    const auto* v = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsNumber(v) && v->valuedouble >= low && v->valuedouble <= high &&
        v->valuedouble == v->valueint ? v->valueint : invalid;
}
inline bool HexId(const std::string& value) {
    return value.size()==32 && value.find_first_not_of("0123456789abcdef")==std::string::npos;
}
inline bool Hex32(const std::string& value, std::array<uint8_t,32>& out) {
    if (value.size()!=64) return false;
    const std::string digits="0123456789abcdef";
    for (size_t i=0; i<out.size(); ++i) {
        auto a=digits.find(value[i*2]), b=digits.find(value[i*2+1]);
        if (a==std::string::npos || b==std::string::npos) return false;
        out[i]=static_cast<uint8_t>(a*16+b);
    }
    return true;
}
inline bool Authentic(const std::string& challenge,const std::string& program,const std::string& proof) {
    if (challenge.empty() || challenge.size()>1024 || program.empty() || program.size()>8192) return false;
    std::array<uint8_t,32> key{}, signature{};
    if (!Hex32(proof,signature) || !Hex32(Settings("device_auth").GetString("key"),key) || psa_crypto_init()!=PSA_SUCCESS) return false;
    psa_key_attributes_t attributes=PSA_KEY_ATTRIBUTES_INIT;
    const auto algorithm=PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_set_key_type(&attributes,PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes,PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attributes,algorithm);
    psa_key_id_t handle=PSA_KEY_ID_NULL;
    const auto status=psa_import_key(&attributes,key.data(),key.size(),&handle);
    psa_reset_key_attributes(&attributes);
    std::fill(key.begin(),key.end(),0);
    if (status!=PSA_SUCCESS) return false;
    const std::string signed_text="xiaozhi-s31-plan-v1\n"+challenge+"\n"+program;
    const auto check=psa_mac_verify(handle,algorithm,reinterpret_cast<const uint8_t*>(signed_text.data()),signed_text.size(),signature.data(),signature.size());
    psa_destroy_key(handle);
    return check==PSA_SUCCESS;
}
struct Program {
    std::string id, invitation, stop_rule;
    int version=0;
    int64_t deadline=0;
    std::vector<std::string> steps;
    bool active() const {return !id.empty() && esp_timer_get_time()<deadline;}
};
inline Program installed;
inline std::string last_event;
inline bool Install(const std::string& envelope,const std::string& challenge) {
    Json root(cJSON_Parse(envelope.c_str()),cJSON_Delete);
    const auto wire=Field(root.get(),"program");
    if (!Authentic(challenge,wire,Field(root.get(),"proof"))) return false;
    Json doc(cJSON_Parse(wire.c_str()),cJSON_Delete);
    if (cJSON_IsTrue(cJSON_GetObjectItem(doc.get(),"clear"))) {installed={};last_event.clear();return true;}
    Program next;
    next.id=Field(doc.get(),"id");next.invitation=Field(doc.get(),"invitation");next.stop_rule=Field(doc.get(),"stopRule");
    next.version=Integer(doc.get(),"version",1,INT32_MAX,0);
    const int ttl=Integer(doc.get(),"ttl",1,14*86400,0);
    const auto* steps=cJSON_GetObjectItem(doc.get(),"steps");
    if (!HexId(next.id) || !next.version || !ttl || next.invitation.empty() || next.stop_rule.empty() ||
        !cJSON_IsArray(steps) || cJSON_GetArraySize(steps)<1 || cJSON_GetArraySize(steps)>4) return false;
    const cJSON* item=nullptr;
    cJSON_ArrayForEach(item,steps) {
        if (!cJSON_IsString(item) || !item->valuestring || !*item->valuestring || strlen(item->valuestring)>960) return false;
        next.steps.emplace_back(item->valuestring);
    }
    next.deadline=esp_timer_get_time()+static_cast<int64_t>(ttl)*1000000;
    if (installed.id!=next.id || installed.version!=next.version) last_event.clear();
    installed=std::move(next);
    return true;
}
inline void AddReceipt(cJSON* body) {
    cJSON_AddNumberToObject(body,"planProtocol",1);
    if (installed.active()) {
        cJSON_AddStringToObject(body,"receivedPlan",installed.id.c_str());
        cJSON_AddNumberToObject(body,"receivedPlanVersion",installed.version);
    } else { installed={}; }
}
inline std::string ReadLine(const std::string& id,int version,int index,const std::string& event) {
    if (!installed.active() || installed.id!=id || installed.version!=version || !HexId(event) ||
            event==last_event || index < -1 || index>=static_cast<int>(installed.steps.size())) return {};
    last_event=event;
    return index<0?installed.invitation:installed.steps.at(index);
}
}
