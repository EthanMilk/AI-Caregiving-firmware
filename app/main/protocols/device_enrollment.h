#pragma once

#include <cJSON.h>
#include <string>

// The private enrollment key never leaves this device. Public envelopes can be
// retried without disclosing or rotating the ordinary HMAC credential.
class DeviceEnrollment {
public:
    static std::string PublicKey();
    static bool Apply(const cJSON* envelope);
};
