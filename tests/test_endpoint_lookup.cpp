// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// From the device text of an audio source to the endpoint it means, against a machine with a given set of devices.

#include <gtest/gtest.h>

#include <mmdeviceapi.h>
#include <propsys.h>
#include <windows.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "common/config/audio_device_selector.h"
#include "mediaengine/audio/endpoint_lookup.h"

namespace {

using ce::audio_device::ClassifySelector;
using ce::audio_device::MatchName;
using ce::audio_device::Selector;
using ce::audio_device::WithoutPortNumber;

TEST(AudioDeviceSelectorTest, NothingAndCommunicationsFollowWindowsEverythingElseIsADevice) {
    EXPECT_EQ(ClassifySelector(""), Selector::Default);
    EXPECT_EQ(ClassifySelector("communications"), Selector::Communications);
    EXPECT_EQ(ClassifySelector("Communications"), Selector::Communications);
    EXPECT_EQ(ClassifySelector("communication"), Selector::Device);
    EXPECT_EQ(ClassifySelector("{0.0.0.00000000}.{a}"), Selector::Device);
}

TEST(AudioDeviceSelectorTest, OnlyAPortNumberIsTakenOutOfAName) {
    EXPECT_EQ(WithoutPortNumber("Microphone (2- USB Mic)"), "Microphone (USB Mic)");
    EXPECT_EQ(WithoutPortNumber("Microphone (12- USB Mic)"), "Microphone (USB Mic)");
    EXPECT_EQ(WithoutPortNumber("Microphone (USB Mic)"), "Microphone (USB Mic)");
    EXPECT_EQ(WithoutPortNumber("Speakers (2 in 1)"), "Speakers (2 in 1)");
    EXPECT_EQ(WithoutPortNumber("Speakers (- x)"), "Speakers (- x)");
    EXPECT_EQ(WithoutPortNumber("Speakers"), "Speakers");
    EXPECT_EQ(WithoutPortNumber("Speakers (2"), "Speakers (2");
}

TEST(AudioDeviceSelectorTest, ANameMeansTheDeviceCalledThatOrItsOnlyRenumberedSelf) {
    const std::vector<std::string> names{"Speakers (Card)", "Microphone (2- USB Mic)", "TV (HDMI)", "TV (HDMI)"};
    const auto match = [](const std::vector<std::string>& list, const char* wanted) {
        return MatchName(list, wanted).value_or(ce::audio_device::NameMatch{list.size(), 0, false});
    };
    EXPECT_EQ(match(names, "speakers (card)").index, 0u);
    EXPECT_EQ(match(names, "Microphone (USB Mic)").index, 1u);
    EXPECT_TRUE(match(names, "Microphone (USB Mic)").renumbered);
    EXPECT_TRUE(match(names, "Microphone (3- USB Mic)").renumbered);
    EXPECT_EQ(match(names, "TV (HDMI)").index, 2u);
    EXPECT_EQ(match(names, "TV (HDMI)").sameName, 2u);
    EXPECT_FALSE(MatchName(names, "Headset"));
    EXPECT_FALSE(MatchName({}, "Headset"));
    // Two that differ only in the number: the settings meant one of them, and nothing says which.
    EXPECT_FALSE(MatchName({"Mic (2- USB)", "Mic (3- USB)"}, "Mic (USB)"));
    EXPECT_EQ(match({"Mic (2- USB)", "Mic (USB)"}, "Mic (USB)").index, 1u) << "its own name wins";
}

TEST(AudioDeviceSelectorTest, TheCasesSharedWithTheSettingsPageHold) {
    struct Case {
        std::string names;
        std::string wanted;
        int index;
    };
    const std::vector<Case> cases = {
#define CE_DEVICE_CASE(names, wanted, index) {names, wanted, index},
#include "audio_device_selector_cases.inc"
#undef CE_DEVICE_CASE
    };
    for (const Case& item : cases) {
        std::vector<std::string> names;
        for (size_t start = 0; start <= item.names.size();) {
            const size_t end = (std::min)(item.names.find('|', start), item.names.size());
            names.push_back(item.names.substr(start, end - start));
            start = end + 1;
        }
        const auto match = MatchName(names, item.wanted);
        EXPECT_EQ(match ? static_cast<int>(match->index) : -1, item.index) << item.names << " / " << item.wanted;
    }
}

// The least of COM that FindEndpoint touches. Objects live on the stack of the test; the counts only prove that every
// reference handed out is given back.
template <typename Interface>
class Counted : public Interface {
public:
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ++references;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        return --references;
    }
    ULONG references = 0;
};

class Properties final : public Counted<IPropertyStore> {
public:
    explicit Properties(std::wstring name) : name_(std::move(name)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
        *object = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD, PROPERTYKEY*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override {
        EXPECT_EQ(key.pid, 14u);
        value->vt = VT_LPWSTR;
        value->pwszVal = static_cast<LPWSTR>(CoTaskMemAlloc((name_.size() + 1) * sizeof(wchar_t)));
        std::copy(name_.c_str(), name_.c_str() + name_.size() + 1, value->pwszVal);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Commit() override {
        return E_NOTIMPL;
    }

private:
    std::wstring name_;
};

class Endpoint final : public Counted<IMMDevice> {
public:
    class Flow final : public IMMEndpoint {
    public:
        explicit Flow(Endpoint& owner) : owner_(owner) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override {
            return owner_.AddRef();
        }
        ULONG STDMETHODCALLTYPE Release() override {
            return owner_.Release();
        }
        HRESULT STDMETHODCALLTYPE GetDataFlow(EDataFlow* answer) override {
            *answer = owner_.flow;
            return S_OK;
        }

    private:
        Endpoint& owner_;
    };

    Endpoint(std::wstring endpointId, std::wstring name, EDataFlow dataFlow, DWORD endpointState = DEVICE_STATE_ACTIVE)
        : id(std::move(endpointId)), flow(dataFlow), state(endpointState), properties(std::move(name)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!IsEqualIID(iid, __uuidof(IMMEndpoint))) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        *object = &flowOf;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Activate(REFIID, DWORD, PROPVARIANT*, void**) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore** store) override {
        properties.AddRef();
        *store = &properties;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* value) override {
        *value = state;
        return S_OK;
    }

    std::wstring id;
    EDataFlow flow;
    DWORD state;
    Properties properties;
    Flow flowOf{*this};
};

class Machine final : public Counted<IMMDeviceEnumerator> {
public:
    class Collection final : public Counted<IMMDeviceCollection> {
    public:
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        HRESULT STDMETHODCALLTYPE GetCount(UINT* count) override {
            *count = static_cast<UINT>(devices.size());
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Item(UINT index, IMMDevice** device) override {
            devices[index]->AddRef();
            *device = devices[index];
            return S_OK;
        }
        std::vector<Endpoint*> devices;
    };

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
        *object = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD states, IMMDeviceCollection** found) override {
        EXPECT_EQ(states, static_cast<DWORD>(DEVICE_STATE_ACTIVE));
        collection.devices.clear();
        for (const auto& endpoint : endpoints) {
            if (endpoint->flow == flow && endpoint->state == DEVICE_STATE_ACTIVE)
                collection.devices.push_back(endpoint.get());
        }
        collection.AddRef();
        *found = &collection;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** device) override {
        Endpoint* const chosen = defaults[flow][role];
        *device = chosen;
        if (!chosen)
            return E_NOTFOUND;
        chosen->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** device) override {
        *device = nullptr;
        for (const auto& endpoint : endpoints) {
            if (endpoint->id == id) {
                endpoint->AddRef();
                *device = endpoint.get();
                return S_OK;
            }
        }
        return E_INVALIDARG;
    }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient*) override {
        return E_NOTIMPL;
    }

    Endpoint& Add(std::wstring id, std::wstring name, EDataFlow flow, DWORD state = DEVICE_STATE_ACTIVE) {
        endpoints.push_back(std::make_unique<Endpoint>(std::move(id), std::move(name), flow, state));
        return *endpoints.back();
    }

    std::vector<std::unique_ptr<Endpoint>> endpoints;
    Endpoint* defaults[2][3] = {};
    Collection collection;
};

class EndpointLookupTest : public ::testing::Test {
protected:
    // The endpoint a text means, with its reference given back and none left behind.
    const Endpoint* Find(const std::string& selector, EDataFlow flow) {
        IMMDevice* device = ce::audio::FindEndpoint(&machine, selector, flow);
        if (device)
            device->Release();
        for (const auto& endpoint : machine.endpoints) {
            EXPECT_EQ(endpoint->references, 0u) << "a reference leaked";
            EXPECT_EQ(endpoint->properties.references, 0u);
        }
        EXPECT_EQ(machine.collection.references, 0u);
        return static_cast<const Endpoint*>(device);
    }

    Machine machine;
    Endpoint& speakers = machine.Add(L"{out}.{speakers}", L"Speakers (Card)", eRender);
    Endpoint& headset = machine.Add(L"{out}.{headset}", L"Headset (2- USB)", eRender);
    Endpoint& mic = machine.Add(L"{in}.{mic}", L"Headset (2- USB)", eCapture);
    Endpoint& unplugged = machine.Add(L"{out}.{tv}", L"TV (HDMI)", eRender, DEVICE_STATE_UNPLUGGED);
};

TEST_F(EndpointLookupTest, TheTwoWindowsDefaultsAreToldApart) {
    machine.defaults[eRender][eConsole] = &speakers;
    machine.defaults[eRender][eCommunications] = &headset;
    EXPECT_EQ(Find("", eRender), &speakers);
    EXPECT_EQ(Find("communications", eRender), &headset);
    EXPECT_EQ(Find("", eCapture), nullptr) << "no default input";
    EXPECT_EQ(ce::audio::FollowedRole(""), eConsole);
    EXPECT_EQ(ce::audio::FollowedRole("Communications"), eCommunications);
    EXPECT_FALSE(ce::audio::FollowedRole("Speakers (Card)"));
}

TEST_F(EndpointLookupTest, ADeviceIsFoundByIdAndByNameWithinItsFlow) {
    machine.defaults[eRender][eConsole] = &speakers;
    EXPECT_EQ(Find("{out}.{headset}", eRender), &headset);
    EXPECT_EQ(Find("Headset (2- USB)", eRender), &headset);
    EXPECT_EQ(Find("Headset (2- USB)", eCapture), &mic);
    EXPECT_EQ(Find("Headset (USB)", eCapture), &mic) << "plugged into another port meanwhile";
}

// An absent device used to be replaced by the Windows default, so the file held another one and the result said "saved".
TEST_F(EndpointLookupTest, AnAbsentDeviceIsNeverReplacedByAnother) {
    machine.defaults[eRender][eConsole] = &speakers;
    machine.defaults[eCapture][eConsole] = &mic;
    EXPECT_EQ(Find("{out}.{tv}", eRender), nullptr) << "unplugged";
    EXPECT_EQ(Find("TV (HDMI)", eRender), nullptr) << "unplugged";
    EXPECT_EQ(Find("{out}.{speakers}", eCapture), nullptr) << "an output is no microphone";
    EXPECT_EQ(Find("Gone", eRender), nullptr);
    EXPECT_EQ(ce::audio::FindEndpoint(nullptr, "", eRender), nullptr);
}

}  // namespace
