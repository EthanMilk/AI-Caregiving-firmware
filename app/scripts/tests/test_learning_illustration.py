"""Compile the real bounded thumbnail parser with a deterministic RGB565 fixture."""
import base64
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]


class LearningIllustrationTest(unittest.TestCase):
    def test_valid_thumbnail_and_malformed_padding_hash_and_size(self):
        compiler=shlex.split(os.environ.get('CXX','c++'))
        cjson=Path(os.environ.get('XIAOZHI_CJSON_SOURCE',str(ROOT/'managed_components/espressif__cjson/cJSON')))
        if not shutil.which(compiler[0]) or not (cjson/'cJSON.c').is_file():
            self.skipTest('host compiler and cJSON sources required')
        raw=bytes(n%256 for n in range(6272));checksum=2166136261
        for byte in raw:checksum=((checksum^byte)*16777619)&0xffffffff
        code=r'''
#include "main/boards/espressif/esp-sparkbot/learning_illustration.h"
#include <cassert>
#include <string>
int main(){
auto* card=cJSON_CreateObject();
cJSON_AddStringToObject(card,"illustrationData","DATA");
cJSON_AddStringToObject(card,"illustrationHash","HASH");
std::vector<uint8_t> image;
assert(sparkbot::ParseLearningIllustration(card,image)&&image.size()==6272);
for(size_t n=0;n<image.size();++n)assert(image[n]==n%256);
cJSON_ReplaceItemInObject(card,"illustrationHash",cJSON_CreateString("00000000"));
assert(!sparkbot::ParseLearningIllustration(card,image));assert(image.size()==6272);
cJSON_ReplaceItemInObject(card,"illustrationHash",cJSON_CreateString("HASH"));
auto* payload=cJSON_GetObjectItem(card,"illustrationData");
payload->valuestring[8363]='A';assert(!sparkbot::ParseLearningIllustration(card,image));
payload->valuestring[8363]='=';payload->valuestring[8362]='B';
assert(!sparkbot::ParseLearningIllustration(card,image));
cJSON_ReplaceItemInObject(card,"illustrationData",cJSON_CreateString("AAAA"));
assert(!sparkbot::ParseLearningIllustration(card,image));cJSON_Delete(card);
}'''.replace("DATA",base64.b64encode(raw).decode()).replace("HASH",format(checksum,'08x'))
        with tempfile.TemporaryDirectory() as directory:
            folder=Path(directory);source=folder/'illustration.cc';source.write_text(code,encoding='utf-8')
            binary=folder/('illustration.exe' if os.name=='nt' else 'illustration')
            subprocess.run(compiler+['-std=c++17','-I'+str(ROOT),'-I'+str(cjson),str(source),str(cjson/'cJSON.c'),'-o',str(binary)],check=True,capture_output=True)
            subprocess.run([str(binary)],check=True,capture_output=True)
