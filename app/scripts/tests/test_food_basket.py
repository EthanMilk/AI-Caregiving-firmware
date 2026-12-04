"""Validate the real firmware food parser against cJSON without a display or network."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class FoodBasketTests(unittest.TestCase):
    def test_only_bounded_known_food_ids_and_integer_quantities_are_renderable(self):
        compiler = shlex.split(os.environ.get('CXX', 'c++'))
        cjson = Path(os.environ.get('XIAOZHI_CJSON_SOURCE', str(ROOT / 'managed_components/espressif__cjson/cJSON')))
        if not shutil.which(compiler[0]) or not (cjson / 'cJSON.c').is_file():
            self.skipTest('host compiler and firmware cJSON sources required')
        code = r'''
#include "main/boards/espressif/esp-sparkbot/food_basket.h"
#include <cassert>
#include <string>
bool parse(const char* raw, std::vector<sparkbot::FoodBasketItem>& items) {
    auto* json=cJSON_Parse(raw);
    bool ok=sparkbot::ParseFoodBasket(json,items); cJSON_Delete(json); return ok;
}
int main() {
    std::vector<sparkbot::FoodBasketItem> items;
    assert(parse(R"([{"id":"apple","quantity":0},{"id":"cake","quantity":999999}])",items));
    assert(items.size()==2 && items[0].asset->thumbnail!=nullptr && items[1].quantity==999999);
    for(const auto* bad : {"null","{}","[]",
        R"([{"id":"http://attacker/image","quantity":1}])",
        R"([{"id":"apple","quantity":-1}])",R"([{"id":"apple","quantity":1000000}])",
        R"([{"id":"apple","quantity":1.5}])",R"([{"id":"apple","quantity":true}])",
        R"([{"id":"apple","quantity":1e30}])",R"([{"id":"apple","quantity":"3"}])",
        R"([{"id":"apple","quantity":1},{"id":"apple","quantity":2}])"}) assert(!parse(bad,items));
    std::string all="[";
    for(const auto& food:sparkbot::pet_assets::foods) {
        if(all.size()>1) all+=",";
        all+="{\"id\":\""+std::string(food.id)+"\",\"quantity\":7}";
    }
    assert(parse((all+"]").c_str(),items) && items.size()==10);
    assert(!parse((all+",{\"id\":\"pear\",\"quantity\":1}]").c_str(),items));
}
'''
        with tempfile.TemporaryDirectory() as directory:
            directory=Path(directory);source=directory/'basket.cc';source.write_text(code,encoding='utf-8')
            binary=directory/('basket.exe' if os.name=='nt' else 'basket')
            subprocess.run(compiler+['-std=c++17','-I',str(ROOT),'-I',str(cjson),str(source),str(cjson/'cJSON.c'),'-o',str(binary)],check=True,timeout=120)
            subprocess.run([str(binary)],check=True,timeout=15)
