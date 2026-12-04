#pragma once
#include <cJSON.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <string>
#include <vector>
#include "offline_starter_data.h"
#include "settings.h"

namespace sparkbot {
// Explicit button-controlled text reading. No microphone, cloud model, synthetic score, or book
// upload.
class OfflineStarter {
    bool active_ = false;
    int item_ = 0, page_ = 0;
    int valid_until_ = 0;
    std::chrono::steady_clock::time_point last_access_;

public:
    bool active() const {
        return active_ && std::time(nullptr) < valid_until_ &&
               std::chrono::steady_clock::now() - last_access_ < std::chrono::seconds(120);
    }
    void Stop() { active_ = false; }
    void Configure(int grade, int until) {
        if (grade < 0 || grade > 12 || until < 0)
            return;
        Settings settings("offline", true);
        if (settings.GetInt("grade", 0) != grade) {
            settings.SetInt("grade", grade);
            settings.SetInt("item", 0);
            settings.SetInt("page", 0);
            active_ = false;
        }
        valid_until_ = until;
        const int previous = settings.GetInt("until", 0);
        if (until == 0 || previous == 0 || until - previous > 1800 || until < previous)
            if (previous != until)
                settings.SetInt("until", until);
        if (grade == 0 || until == 0)
            active_ = false;
    }
    std::string Open(bool next_item = false, bool next_page = false) {
        Settings settings("offline", true);
        const int grade = settings.GetInt("grade", 0);
        const auto now = std::time(nullptr);
        if (grade < 1 || grade > 12 || now < 1700000000 || now >= settings.GetInt("until", 0)) {
            active_ = false;
            return {};
        }
        valid_until_ = settings.GetInt("until", 0);
        auto* root = cJSON_Parse(kOfflineStarter.data());
        std::vector<const cJSON*> items;
        for (auto* entry = root ? root->child : nullptr; entry; entry = entry->next) {
            auto* year = cJSON_GetObjectItem(entry, "grade");
            auto* min = cJSON_GetObjectItem(entry, "minGrade");
            auto* max = cJSON_GetObjectItem(entry, "maxGrade");
            if ((cJSON_IsNumber(year) && year->valueint == grade) ||
                (cJSON_IsNumber(min) && cJSON_IsNumber(max) && grade >= min->valueint &&
                 grade <= max->valueint))
                items.push_back(entry);
        }
        if (items.empty()) {
            cJSON_Delete(root);
            return {};
        }
        if (!active()) {
            item_ = settings.GetInt("item", 0);
            page_ = settings.GetInt("page", 0);
        }
        if (next_item) {
            ++item_;
            page_ = 0;
        }
        item_ = (item_ < 0 ? 0 : item_) % items.size();
        auto* entry = items[item_];
        auto* pages = cJSON_GetObjectItem(entry, "pages");
        const int count = cJSON_GetArraySize(pages);
        if (next_page && page_ + 1 < count)
            ++page_;
        if (page_ < 0 || page_ >= count)
            page_ = 0;
        auto* card = cJSON_CreateObject();
        auto id = "offline-" + std::to_string(grade) + "-" + std::to_string(item_);
        cJSON_AddStringToObject(card, "id", id.c_str());
        cJSON_AddStringToObject(card, "title", cJSON_GetObjectItem(entry, "title")->valuestring);
        cJSON_AddStringToObject(card, "strokeData", "");
        cJSON_AddNumberToObject(card, "autoCloseMs",
                                std::clamp<int64_t>((valid_until_ - now) * 1000, 1000, 120000));
        auto* text = cJSON_GetArrayItem(pages, page_);
        auto* card_pages = cJSON_AddArrayToObject(card, "pages");
        // Learning cards enforce a bounded UTF-8 page size. Split long licensed paragraphs safely.
        std::string page = cJSON_IsString(text) ? text->valuestring : "";
        while (!page.empty()) {
            size_t end = std::min(page.size(), size_t{300});
            while (end < page.size() && (static_cast<unsigned char>(page[end]) & 0xc0) == 0x80)
                --end;
            cJSON_AddItemToArray(card_pages, cJSON_CreateString(page.substr(0, end).c_str()));
            page.erase(0, end);
        }
        auto detail = "离线文字 " + std::to_string(page_ + 1) + "/" + std::to_string(count) +
                      " · 单击下一段/双击换篇/长按退出";
        cJSON_AddStringToObject(card, "detail", detail.c_str());
        char* raw = cJSON_PrintUnformatted(card);
        std::string result = raw ? raw : "";
        cJSON_free(raw);
        cJSON_Delete(card);
        cJSON_Delete(root);
        if (settings.GetInt("item", -1) != item_)
            settings.SetInt("item", item_);
        if (settings.GetInt("page", -1) != page_)
            settings.SetInt("page", page_);
        active_ = true;
        last_access_ = std::chrono::steady_clock::now();
        return result;
    }
};
}  // namespace sparkbot
