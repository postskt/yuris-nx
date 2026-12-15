// config.hpp — config.json 装载（密钥只从 config 读, 见 frozen-spec.md §6）
#pragma once
#include "util.hpp"

namespace ynx {

struct Config {
    uint32_t engine_version = 0;
    uint32_t ystb_key = 0;
    bool ystb_encrypted = true;
    std::string yscm_path;                     // 卷内路径，如 "ysbin\ysc.ybn"
    std::string key_source;                    // "default" / "lnos-guess" / "crc32-string:NAME"
    std::vector<std::string> volumes;          // 相对 --root 的卷路径
    // fill27: 大卷按需装载名单（config 驱动；env YURIS_LAZY_VOL 仍优先）。
    // 只影响装载策略，不改变卷/脚本语义。
    std::vector<std::string> lazy_volumes;
    std::vector<std::pair<uint16_t, uint16_t>> shell_var_ids;
    bool gbk_text = false;
    std::vector<uint32_t> cp932_word_scripts;

    uint16_t shell_var(uint16_t id) const {
        for (const auto& [known, actual] : shell_var_ids)
            if (known == id) return actual;
        return id;
    }

    static Config load(const std::string& path) {
        Bytes raw = read_file(path);
        Json j = Json::parse(std::string(raw.begin(), raw.end()));
        Config c;
        c.engine_version = uint32_t(j.find("engine_version")->as_int());
        const Json* k = j.find("ystb_key");
        if (k->type == Json::Str) {
            const std::string& s = k->as_str();
            c.ystb_key = uint32_t(std::stoul(s, nullptr, 0));   // 支持 "0x..." 前缀
        } else c.ystb_key = uint32_t(k->as_int());
        c.ystb_encrypted = j.find("ystb_encrypted")->as_bool();
        c.yscm_path = j.find("yscm_path")->as_str();
        if (const Json* ks = j.find("key_source")) c.key_source = ks->as_str();
        for (const auto& v : j.find("volumes")->arr) c.volumes.push_back(v.as_str());
        if (const Json* lv = j.find("lazy_volumes"))
            for (const auto& v : lv->arr) c.lazy_volumes.push_back(v.as_str());
        if (const Json* encoding = j.find("text_encoding")) {
            const auto& name = encoding->as_str();
            if (name != "gbk" && name != "cp932") throw std::runtime_error("config: unknown text encoding");
            c.gbk_text = name == "gbk";
        }
        if (const Json* scripts = j.find("cp932_word_scripts")) {
            for (const auto& script : scripts->arr) {
                const auto id = script.as_int();
                if (id < 0 || id > UINT32_MAX) throw std::runtime_error("config: script ID out of range");
                c.cp932_word_scripts.push_back(uint32_t(id));
            }
        }
        if (const Json* vars = j.find("shell_var_ids")) {
            for (const auto& pair : vars->arr) {
                if (pair.arr.size() != 2) throw std::runtime_error("config: expected a shell variable ID pair");
                const auto known = pair.arr[0].as_int(), actual = pair.arr[1].as_int();
                if (known < 1 || known > UINT16_MAX || actual < 1 || actual > UINT16_MAX)
                    throw std::runtime_error("config: shell variable ID out of range");
                c.shell_var_ids.emplace_back(known, actual);
            }
        }
        return c;
    }
};

} // namespace ynx
