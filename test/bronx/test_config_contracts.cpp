#include "config.h"
#include "test_util.h"
#include <barrier>
#include <thread>

using namespace bronx;

template<class T>
void containerShape(const char* name, const T& expected, const char* yaml, const char* empty) {
    auto config = BxConfig::Lookup<T>(name, T{});
    TEST_CHECK(config->fromString(yaml));
    TEST_CHECK(config->getValue() == expected);
    const auto encoded = config->toString();
    for (const char* bad : {"wrong-shape", "null"}) {
        TEST_CHECK(!config->fromString(bad));
        TEST_CHECK(config->getValue() == expected);
    }
    TEST_CHECK(config->fromString(empty));
    TEST_CHECK(config->getValue().empty());
    TEST_CHECK(config->fromString(encoded));
    TEST_CHECK(config->getValue() == expected);
}

int main() {
    auto flag = BxConfig::Lookup<bool>("contract.flag", true);
    TEST_CHECK(BxConfig::LoadFromYaml(YAML::Load("contract: {flag: false}")));
    TEST_CHECK(!flag->getValue());
    TEST_CHECK(BxConfig::LoadFromYaml(YAML::Load("contract: {flag: true}")));
    TEST_CHECK(flag->getValue());
    TEST_CHECK(flag->fromString("0") && !flag->getValue());
    TEST_CHECK(flag->fromString("1") && flag->getValue());
    TEST_CHECK(!flag->fromString("invalid") && flag->getValue());
    containerShape<std::vector<int>>("contract.vector", {1, 2}, "[1, 2]", "[]");
    containerShape<std::list<int>>("contract.list", {1, 2}, "[1, 2]", "[]");
    containerShape<std::set<int>>("contract.set", {1, 2}, "[2, 1, 1]", "[]");
    containerShape<std::unordered_set<int>>("contract.uset", {1, 2}, "[1, 2]", "[]");
    containerShape<std::map<std::string, int>>("contract.map", {{"one", 1}}, "{one: 1}", "{}");
    containerShape<std::unordered_map<std::string, int>>("contract.umap", {{"one", 1}}, "{one: 1}", "{}");

    auto value = BxConfig::Lookup<int>("contract.value", 0);
    auto other = BxConfig::Lookup<int>("contract.other", 0);
    std::atomic<int> callbacks{0};
    uint64_t listener = 0;
    listener = value->addListener([&](int before, int after) {
        TEST_CHECK_EQ(before, 0);
        TEST_CHECK_EQ(after, 1);
        TEST_CHECK_EQ(value->getValue(), 1);
        other->setValue(7);
        value->delListener(listener);
        ++callbacks;
    });
    TEST_CHECK(BxConfig::LoadFromYaml(YAML::Load("CONTRACT: {VALUE: 1}")));
    TEST_CHECK_EQ(callbacks.load(), 1);
    TEST_CHECK_EQ(other->getValue(), 7);
    TEST_CHECK(BxConfig::LoadFromYaml(YAML::Load("contract: {value: 1}")));
    TEST_CHECK_EQ(callbacks.load(), 1);
    // A failed key must not hide failure; valid keys remain individually applied.
    TEST_CHECK(!BxConfig::LoadFromYaml(YAML::Load("contract: {value: bad, other: 8}")));
    TEST_CHECK_EQ(value->getValue(), 1);
    TEST_CHECK_EQ(other->getValue(), 8);
    TEST_CHECK(BxConfig::LoadFromYaml(YAML::Load("unknown: {value: 2}")));
    TEST_CHECK(!BxConfig::LookupBase("unknown.value"));
    TEST_CHECK(!BxConfig::Lookup<std::string>("contract.value", "wrong-type"));
    bool rejected = false;
    try { BxConfig::Lookup<int>("invalid-key", 0); }
    catch (const std::invalid_argument&) { rejected = true; }
    TEST_CHECK(rejected);
    int visited = 0;
    BxConfig::Visit([&](BxConfigVarBase::ptr item) {
        if (item->getName() == "contract.value") {
            TEST_CHECK(BxConfig::Lookup<int>(item->getName()) == value);
            ++visited;
        }
    });
    TEST_CHECK_EQ(visited, 1);

    std::barrier start(5);
    std::vector<std::thread> readers;
    std::atomic<bool> finished{false}, valid{true};
    for (int i = 0; i < 4; ++i) readers.emplace_back([&] {
        start.arrive_and_wait();
        do {
            auto number = value->getValue();
            if (number < 1 || number > 500) valid = false;
            if (BxConfig::Lookup<int>("contract.value") != value) valid = false;
        } while (!finished.load());
    });
    start.arrive_and_wait();
    for (int i = 1; i <= 500; ++i) value->setValue(i);
    finished = true;
    for (auto& reader : readers) reader.join();
    TEST_CHECK(valid.load());
    TEST_CHECK_EQ(value->getValue(), 500);
    return TEST_SUMMARY();
}
