#pragma once

#include "pet_assets.h"

#include <cJSON.h>
#include <cmath>
#include <cstring>
#include <vector>

namespace sparkbot {
struct FoodBasketItem {
    const pet_assets::Food* asset;
    int quantity;
};

// Images and names are compiled assets. No network image, path, or allocation from a quantity.
inline bool ParseFoodBasket(const cJSON* value, std::vector<FoodBasketItem>& result) {
    result.clear();
    if (!cJSON_IsArray(value) || cJSON_GetArraySize(value) < 1 || cJSON_GetArraySize(value) > 10)
        return false;
    for (const auto* row = value->child; row != nullptr; row = row->next) {
        const auto* id = cJSON_GetObjectItemCaseSensitive(row, "id");
        const auto* quantity = cJSON_GetObjectItemCaseSensitive(row, "quantity");
        if (!cJSON_IsObject(row) || !cJSON_IsString(id) || id->valuestring == nullptr ||
            std::strlen(id->valuestring) > 24 || !cJSON_IsNumber(quantity) ||
            !std::isfinite(quantity->valuedouble) || quantity->valuedouble != quantity->valueint ||
            quantity->valueint < 0 || quantity->valueint > 999999)
            return false;
        const pet_assets::Food* asset = nullptr;
        for (const auto& food : pet_assets::foods)
            if (std::strcmp(food.id, id->valuestring) == 0)
                asset = &food;
        if (asset == nullptr)
            return false;
        for (const auto& prior : result)
            if (prior.asset == asset)
                return false;
        result.push_back({asset, quantity->valueint});
    }
    return true;
}
}  // namespace sparkbot
