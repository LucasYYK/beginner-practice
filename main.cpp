// C++ 练习器（题库外置 · JSON 版）
// 引擎不含任何题目：启动时扫描 exe 同目录下「题库」文件夹里的 *.json（也兼容旧的 *.txt），
// 实时解析。加题只改 json，不用重新编译。
//
// 编译：
//   g++ -std=c++17 -O2 -static -finput-charset=UTF-8 -fexec-charset=UTF-8 main.cpp -o cpp-practice.exe
//
// 用法：
//   cpp-practice.exe                交互菜单
//   cpp-practice.exe --all          顺序跑完所有题
//   cpp-practice.exe --random 10    随机 10 题
//   cpp-practice.exe --wrong        只跑错题本
//   cpp-practice.exe --list         列出题库，不答题
//   cpp-practice.exe --check        只校验题库格式

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace std;

// ---------- 数据结构 ----------

enum class QType { Choice, Judge, Output, Fill };

struct Question {
    string key;                   // 由题干算出的稳定指纹，错题本用它记账
    QType type;
    string topic;
    string text;
    vector<string> options;
    string answer;
    string explain;
    string source;                // 来自哪个题库文件
};

struct Bank {
    vector<Question> questions;
    vector<string> warnings;
    int files = 0;
};

// AI 辅教配置（菜单要显示状态，所以定义放前面）
struct AIConfig {
    bool enabled = true;
    string provider = "ollama";                                   // ollama / openai
    string baseUrl = "http://127.0.0.1:11434";                     // 预置本地 Ollama 端口
    string model = "qwen2.5:7b";
    string apiKey;
    int timeoutSec = 15;
    int contextChars = 1200;
};

// ---------- 文本工具 ----------

static string trim(const string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static string upper(string s) {
    for (char& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    return s;
}

static string normalize(const string& s) {
    string out;
    for (char c : s) {
        if (isspace(static_cast<unsigned char>(c))) continue;
        out.push_back(static_cast<char>(tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

static bool utf8Valid(const string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t extra = 0;
        if (c < 0x80) extra = 0;
        else if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;
        if (extra > 0 && i + extra >= s.size()) return false;
        for (size_t k = 1; k <= extra; ++k) {
            if (i + k >= s.size()) return false;
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += extra + 1;
    }
    return true;
}

static string gbkToUtf8(const string& bytes) {
    if (bytes.empty()) return bytes;
    int wlen = MultiByteToWideChar(936, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (wlen <= 0) return bytes;
    wstring w(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(936, 0, bytes.data(), static_cast<int>(bytes.size()), &w[0], wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return bytes;
    string u(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &u[0], ulen, nullptr, nullptr);
    return u;
}

// 读文件：自动去 UTF-8 BOM；不是合法 UTF-8 就按 GBK 转一次（兼容记事本另存 ANSI）
static bool readTextFile(const fs::path& p, string& out) {
    ifstream in(p, ios::binary);
    if (!in) return false;
    string raw((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw = raw.substr(3);
    }
    out = utf8Valid(raw) ? raw : gbkToUtf8(raw);
    return true;
}

static string makeKey(const string& text) {
    string n = normalize(text);
    unsigned int h = 2166136261u;
    for (unsigned char c : n) {
        h ^= c;
        h *= 16777619u;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%08x", h);
    return string(buf);
}

// ---------- 极简 JSON 解析器 ----------
// 支持：对象、数组、字符串（含 \" \\ \n \t \uXXXX 转义）、数字、true/false/null
// 额外容错：允许 // 与 /* */ 注释、允许末尾多余逗号（方便手写题库）

struct JNode {
    enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
    bool b = false;
    double num = 0;
    string str;
    vector<JNode> arr;
    vector<pair<string, JNode>> obj;

    const JNode* get(const string& k) const {
        for (auto& p : obj) {
            if (p.first == k) return &p.second;
        }
        return nullptr;
    }
};

class JParser {
public:
    explicit JParser(const string& src) : s_(src) {}

    bool parse(JNode& out) {
        skipSpace();
        if (!parseValue(out)) return false;
        skipSpace();
        if (i_ != s_.size()) {
            fail("文件末尾还有多余内容");
            return false;
        }
        return true;
    }

    const string& error() const { return err_; }

private:
    const string& s_;
    size_t i_ = 0;
    string err_;

    void fail(const string& msg) {
        if (err_.empty()) {
            int line = 1;
            for (size_t k = 0; k < i_ && k < s_.size(); ++k) {
                if (s_[k] == '\n') ++line;
            }
            err_ = msg + "（第 " + to_string(line) + " 行附近）";
        }
    }

    void skipSpace() {
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { ++i_; continue; }
            if (c == '/' && i_ + 1 < s_.size() && s_[i_ + 1] == '/') {
                while (i_ < s_.size() && s_[i_] != '\n') ++i_;
                continue;
            }
            if (c == '/' && i_ + 1 < s_.size() && s_[i_ + 1] == '*') {
                i_ += 2;
                while (i_ + 1 < s_.size() && !(s_[i_] == '*' && s_[i_ + 1] == '/')) ++i_;
                i_ = (i_ + 2 <= s_.size()) ? i_ + 2 : s_.size();
                continue;
            }
            break;
        }
    }

    bool parseValue(JNode& out) {
        skipSpace();
        if (i_ >= s_.size()) { fail("内容不完整"); return false; }
        char c = s_[i_];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            out.kind = JNode::Str;
            return parseString(out.str);
        }
        if (s_.compare(i_, 4, "true") == 0) { out.kind = JNode::Bool; out.b = true; i_ += 4; return true; }
        if (s_.compare(i_, 5, "false") == 0) { out.kind = JNode::Bool; out.b = false; i_ += 5; return true; }
        if (s_.compare(i_, 4, "null") == 0) { out.kind = JNode::Null; i_ += 4; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* begin = s_.c_str() + i_;
            char* end = nullptr;
            double v = strtod(begin, &end);
            if (end == begin) { fail("数字格式不对"); return false; }
            i_ += static_cast<size_t>(end - begin);
            out.kind = JNode::Num;
            out.num = v;
            return true;
        }
        fail("这里应该是值（字符串 / 数字 / 数组 / 对象）");
        return false;
    }

    bool parseString(string& out) {
        if (i_ >= s_.size() || s_[i_] != '"') { fail("缺少引号"); return false; }
        ++i_;
        out.clear();
        while (i_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[i_]);
            if (c == '"') { ++i_; return true; }
            if (c == '\\') {
                if (i_ + 1 >= s_.size()) { fail("转义不完整"); return false; }
                char e = s_[i_ + 1];
                i_ += 2;
                switch (e) {
                    case 'n': out.push_back('\n'); break;
                    case 't': out.push_back('\t'); break;
                    case 'r': out.push_back('\r'); break;
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'u': {
                        if (i_ + 4 > s_.size()) { fail("\\u 转义不完整"); return false; }
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[i_ + static_cast<size_t>(k)];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            else { fail("\\u 后面不是十六进制"); return false; }
                        }
                        i_ += 4;
                        appendUtf8(out, cp);
                        break;
                    }
                    default: out.push_back(e); break;
                }
                continue;
            }
            if (c < 0x20) { fail("字符串里有未转义的控制字符"); return false; }
            out.push_back(static_cast<char>(c));
            ++i_;
        }
        fail("字符串没有闭合");
        return false;
    }

    static void appendUtf8(string& out, unsigned int cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseArray(JNode& out) {
        out.kind = JNode::Arr;
        ++i_;
        skipSpace();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        while (true) {
            JNode item;
            if (!parseValue(item)) return false;
            out.arr.push_back(item);
            skipSpace();
            if (i_ >= s_.size()) { fail("数组没有闭合"); return false; }
            if (s_[i_] == ',') {
                ++i_;
                skipSpace();
                if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
                continue;
            }
            if (s_[i_] == ']') { ++i_; return true; }
            fail("数组元素之间应该是逗号");
            return false;
        }
    }

    bool parseObject(JNode& out) {
        out.kind = JNode::Obj;
        ++i_;
        skipSpace();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        while (true) {
            skipSpace();
            string key;
            if (!parseString(key)) return false;
            skipSpace();
            if (i_ >= s_.size() || s_[i_] != ':') { fail("键名后面应该是冒号"); return false; }
            ++i_;
            JNode value;
            if (!parseValue(value)) return false;
            out.obj.push_back({key, value});
            skipSpace();
            if (i_ >= s_.size()) { fail("对象没有闭合"); return false; }
            if (s_[i_] == ',') {
                ++i_;
                skipSpace();
                if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
                continue;
            }
            if (s_[i_] == '}') { ++i_; return true; }
            fail("字段之间应该是逗号");
            return false;
        }
    }
};

// ---------- 把 JSON 节点翻译成题目 ----------

static string nodeText(const JNode* n) {
    if (!n) return "";
    if (n->kind == JNode::Str) return n->str;
    if (n->kind == JNode::Num) {
        ostringstream os;
        long long v = static_cast<long long>(n->num);
        if (fabs(n->num - static_cast<double>(v)) < 1e-9) os << v;
        else os << n->num;
        return os.str();
    }
    if (n->kind == JNode::Bool) return n->b ? "true" : "false";
    return "";
}

static const JNode* pick(const JNode& o, initializer_list<const char*> keys) {
    for (const char* k : keys) {
        const JNode* v = o.get(k);
        if (v) return v;
    }
    return nullptr;
}

static QType parseTypeName(const string& s, bool& ok) {
    ok = true;
    string t = trim(s);
    if (t.empty()) { ok = false; return QType::Fill; }
    if (t == "选择" || t == "选择题" || t == "单选" || t == "choice" || t == "Choice") return QType::Choice;
    if (t == "判断" || t == "判断题" || t == "judge" || t == "Judge") return QType::Judge;
    if (t == "输出" || t == "输出预测" || t == "output" || t == "Output") return QType::Output;
    if (t == "填空" || t == "填空题" || t == "fill" || t == "Fill") return QType::Fill;
    ok = false;
    return QType::Fill;
}

static void jsonToBank(const JNode& root, Bank& bank, const string& file) {
    const JNode* list = &root;
    if (root.kind == JNode::Obj) {
        const JNode* a = pick(root, {"questions", "题库", "题目", "items"});
        if (!a || a->kind != JNode::Arr) {
            bank.warnings.push_back(file + "：顶层对象里找不到「questions」数组");
            return;
        }
        list = a;
    }
    if (list->kind != JNode::Arr) {
        bank.warnings.push_back(file + "：顶层必须是数组，或者是含 questions 数组的对象");
        return;
    }

    int index = 0;
    for (const auto& item : list->arr) {
        ++index;
        const string where = file + " 第 " + to_string(index) + " 题";
        if (item.kind != JNode::Obj) {
            bank.warnings.push_back(where + "：不是对象，已跳过");
            continue;
        }

        Question q;
        q.text = trim(nodeText(pick(item, {"question", "text", "题目", "题", "题干"})));
        q.answer = trim(nodeText(pick(item, {"answer", "答案"})));
        q.explain = trim(nodeText(pick(item, {"explain", "解析", "说明"})));
        q.topic = trim(nodeText(pick(item, {"topic", "tag", "标签", "分类", "知识点"})));

        if (const JNode* opts = pick(item, {"options", "选项", "choices"})) {
            if (opts->kind == JNode::Arr) {
                for (const auto& o : opts->arr) q.options.push_back(trim(nodeText(&o)));
            } else {
                bank.warnings.push_back(where + "：「options」必须是数组");
            }
        }
        while (!q.options.empty() && q.options.back().empty()) q.options.pop_back();

        if (q.text.empty()) {
            bank.warnings.push_back(where + "：缺题目文本，已跳过");
            continue;
        }
        if (q.answer.empty()) {
            bank.warnings.push_back(where + "：缺 answer，已跳过");
            continue;
        }

        bool typeOk = false;
        QType declared = parseTypeName(nodeText(pick(item, {"type", "类型", "题型"})), typeOk);

        if (q.options.size() >= 2) {
            q.type = QType::Choice;
        } else if (q.answer == "对" || q.answer == "错") {
            q.type = QType::Judge;
        } else if (typeOk) {
            q.type = declared;
        } else {
            q.type = QType::Fill;
        }

        if (q.type == QType::Choice) {
            string a = upper(q.answer);
            if (a.size() == 1 && a[0] >= '1' && a[0] <= '9') {
                size_t idx = static_cast<size_t>(a[0] - '1');
                if (idx < q.options.size()) a = string(1, static_cast<char>('A' + idx));
            }
            if (a.size() != 1 || a[0] < 'A' || a[0] >= static_cast<char>('A' + q.options.size())) {
                bank.warnings.push_back(where + "：answer 不是有效选项字母，已跳过");
                continue;
            }
            q.answer = a;
        }

        if (q.topic.empty()) q.topic = "未分类";
        q.key = makeKey(q.text);
        q.source = fs::path(file).filename().string();
        bank.questions.push_back(q);
    }
}

// ---------- 旧的 txt 格式（兼容保留） ----------
// 注意：中文全角冒号「：」在 UTF-8 里占 3 字节，切分必须跳过 3 字节，否则会把字符串切成乱码。

static size_t findColon(const string& line, size_t& colonLen) {
    size_t full = line.find("：");
    size_t half = line.find(':');
    if (full != string::npos && (half == string::npos || full <= half)) {
        colonLen = 3;
        return full;
    }
    if (half != string::npos) {
        colonLen = 1;
        return half;
    }
    colonLen = 0;
    return string::npos;
}

static string splitColon(const string& line, string& value) {
    size_t len = 0;
    size_t pos = findColon(line, len);
    if (pos == string::npos) {
        value.clear();
        return trim(line);
    }
    value = trim(line.substr(pos + len));
    return trim(line.substr(0, pos));
}

static void flushTxtQuestion(Bank& bank, Question& q, QType sectionType, const string& file) {
    if (q.text.empty() && q.options.empty()) return;
    if (q.text.empty()) {
        bank.warnings.push_back(file + "：有一条题目缺「题:」行，已跳过");
        q = Question{};
        return;
    }
    if (q.options.size() >= 2) q.type = QType::Choice;
    else if (q.answer == "对" || q.answer == "错") q.type = QType::Judge;
    else q.type = sectionType;

    if (q.answer.empty()) {
        bank.warnings.push_back(file + "：「" + q.text.substr(0, 20) + "…」缺答案，已跳过");
        q = Question{};
        return;
    }
    if (q.type == QType::Choice) {
        string a = upper(q.answer);
        if (a.size() != 1 || a[0] < 'A' || a[0] >= static_cast<char>('A' + q.options.size())) {
            bank.warnings.push_back(file + "：「" + q.text.substr(0, 20) + "…」答案不是有效选项字母，已跳过");
            q = Question{};
            return;
        }
        q.answer = a;
    }
    if (q.topic.empty()) q.topic = "未分类";
    q.key = makeKey(q.text);
    q.source = fs::path(file).filename().string();
    bank.questions.push_back(q);
    q = Question{};
}

static void parseTxtFile(const fs::path& path, Bank& bank, QType& carriedType) {
    string content;
    if (!readTextFile(path, content)) {
        bank.warnings.push_back(path.filename().string() + "：读取失败");
        return;
    }
    const string file = path.filename().string();
    Question q;
    QType sectionType = carriedType;

    stringstream ss(content);
    string raw;
    while (getline(ss, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        string line = trim(raw);
        if (line.empty()) continue;
        if (line.rfind("#", 0) == 0) continue;
        if (line.rfind("//", 0) == 0) continue;

        if (line.rfind("===", 0) == 0 || line.front() == '[') {
            string header = line;
            if (header.rfind("===", 0) == 0) header = trim(header.substr(3));
            if (!header.empty() && header.front() == '[') header = trim(header.substr(1));
            while (!header.empty() && (header.back() == '=' || header.back() == ']')) header.pop_back();
            header = trim(header);
            if (header.find("判断") != string::npos) sectionType = QType::Judge;
            else if (header.find("输出") != string::npos) sectionType = QType::Output;
            else if (header.find("填空") != string::npos) sectionType = QType::Fill;
            else if (header.find("选择") != string::npos || header.find("单选") != string::npos) sectionType = QType::Choice;
            carriedType = sectionType;
            continue;
        }

        string value;
        string field = splitColon(line, value);

        if (field == "题" || field == "题目" || field == "题干" || field == "Q") {
            if (!q.text.empty() || !q.options.empty()) flushTxtQuestion(bank, q, sectionType, file);
            q.text = value;
        } else if (field.size() == 1 && field[0] >= 'A' && field[0] <= 'H' && !q.text.empty()) {
            size_t idx = static_cast<size_t>(field[0] - 'A');
            if (q.options.size() <= idx) q.options.resize(idx + 1);
            q.options[idx] = value;
        } else if (field == "答案" || field == "答") {
            q.answer = value;
        } else if (field == "解析" || field == "说明") {
            q.explain = value;
        } else if (field == "标签" || field == "分类" || field == "知识点") {
            q.topic = value;
        } else if (!q.explain.empty()) {
            q.explain += " " + line;
        }
    }
    flushTxtQuestion(bank, q, sectionType, file);
}

// ---------- 加载题库 ----------

static Bank loadBank(const fs::path& dir) {
    Bank bank;
    if (!fs::exists(dir)) return bank;

    vector<fs::path> jsons;
    vector<fs::path> txts;
    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        string name = e.path().filename().string();
        if (name.rfind("_", 0) == 0) continue;      // 下划线开头：模板/草稿，不参与出题
        if (name.rfind("说明", 0) == 0) continue;
        string ext = e.path().extension().string();
        for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ext == ".json") jsons.push_back(e.path());
        else if (ext == ".txt") txts.push_back(e.path());
    }
    sort(jsons.begin(), jsons.end());
    sort(txts.begin(), txts.end());

    for (auto& f : jsons) {
        string content;
        if (!readTextFile(f, content)) {
            bank.warnings.push_back(f.filename().string() + "：读取失败");
            continue;
        }
        ++bank.files;
        JParser parser(content);
        JNode root;
        if (!parser.parse(root)) {
            bank.warnings.push_back(f.filename().string() + "：JSON 语法错误 —— " + parser.error());
            continue;
        }
        jsonToBank(root, bank, f.filename().string());
    }

    QType carried = QType::Fill;
    for (auto& f : txts) {
        ++bank.files;
        parseTxtFile(f, bank, carried);
    }
    return bank;
}

// ---------- 错题本 ----------

static const fs::path WRONG_BOOK = L"错题本.txt";

static vector<string> loadWrongKeys() {
    vector<string> keys;
    string content;
    if (!readTextFile(WRONG_BOOK, content)) return keys;
    stringstream ss(content);
    string k;
    while (ss >> k) keys.push_back(k);
    return keys;
}

static void saveWrongKeys(const vector<string>& keys) {
    ofstream out(WRONG_BOOK, ios::trunc);
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i) out << ' ';
        out << keys[i];
    }
}

static void addKey(vector<string>& keys, const string& k) {
    if (find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
}

static void removeKey(vector<string>& keys, const string& k) {
    keys.erase(remove(keys.begin(), keys.end(), k), keys.end());
}

// ---------- 交互 ----------

static string typeName(QType t) {
    switch (t) {
        case QType::Choice: return "选择题";
        case QType::Judge:  return "判断题";
        case QType::Output: return "输出预测";
        default:            return "填空题";
    }
}

static string normalizeJudge(const string& s) {
    string u = upper(trim(s));
    if (u == "对" || u == "正确" || u == "T" || u == "TRUE" || u == "Y" || u == "YES" || u == "1") return "对";
    if (u == "错" || u == "错误" || u == "F" || u == "FALSE" || u == "N" || u == "NO" || u == "0") return "错";
    return u;
}

static bool checkAnswer(const Question& q, const string& input) {
    if (q.type == QType::Choice) {
        string u = upper(trim(input));
        if (u.size() == 1 && u[0] >= '1' && u[0] <= '9') {
            size_t idx = static_cast<size_t>(u[0] - '1');
            if (idx < q.options.size()) u = string(1, static_cast<char>('A' + idx));
        }
        return u == q.answer;
    }
    if (q.type == QType::Judge) return normalizeJudge(input) == q.answer;

    string got = normalize(input);
    stringstream ss(q.answer);
    string piece;
    while (getline(ss, piece, '|')) {
        if (normalize(piece) == got) return true;
    }
    return false;
}

static bool askOne(const Question& q, int index, int total) {
    cout << "\n----------------------------------------\n";
    cout << "[" << (index + 1) << "/" << total << "] " << typeName(q.type) << "  ·  " << q.topic << "\n";
    cout << q.text << "\n";

    if (q.type == QType::Choice) {
        cout << "\n";
        for (size_t i = 0; i < q.options.size(); ++i) {
            cout << "  " << static_cast<char>('A' + i) << ". " << q.options[i] << "\n";
        }
        cout << "\n你的答案（A/B/C/D）：";
    } else if (q.type == QType::Judge) {
        cout << "\n你的答案（对/错）：";
    } else {
        cout << "\n你的答案：";
    }

    string line;
    if (!getline(cin, line)) {
        cout << "\n输入结束，提前退出。\n";
        return false;
    }
    bool ok = checkAnswer(q, line);
    cout << "\n" << (ok ? "✔ 答对了！" : "✘ 答错了。") << "  正确答案：" << q.answer << "\n";
    if (!q.explain.empty()) cout << "解析：" << q.explain << "\n";
    cout << "（按回车继续）";
    getline(cin, line);
    return ok;
}

struct Result {
    int right = 0;
    int wrong = 0;
    double seconds = 0.0;
};

static void printReport(const Result& r) {
    int total = r.right + r.wrong;
    double rate = total > 0 ? (r.right * 100.0 / total) : 0.0;
    cout << "\n========================================\n";
    cout << "本轮结束：共 " << total << " 题，答对 " << r.right << " 题，答错 " << r.wrong << " 题\n";
    cout << "正确率：" << static_cast<int>(rate + 0.5) << "%   用时："
         << static_cast<int>(r.seconds + 0.5) << " 秒\n";
    if (rate >= 90.0)      cout << "评级：很棒，基础很扎实。\n";
    else if (rate >= 70.0) cout << "评级：不错，把错题再过一遍就稳了。\n";
    else if (rate >= 50.0) cout << "评级：及格线附近，建议重刷错题本。\n";
    else                   cout << "评级：别急，回到知识点再看一遍解析。\n";
    cout << "========================================\n";
}

static void runSet(const vector<Question*>& list, vector<string>& wrongKeys) {
    Result res;
    auto start = chrono::steady_clock::now();
    for (size_t i = 0; i < list.size(); ++i) {
        const Question& q = *list[i];
        if (askOne(q, static_cast<int>(i), static_cast<int>(list.size()))) {
            ++res.right;
            removeKey(wrongKeys, q.key);
        } else {
            ++res.wrong;
            addKey(wrongKeys, q.key);
        }
        saveWrongKeys(wrongKeys);
    }
    auto end = chrono::steady_clock::now();
    res.seconds = chrono::duration<double>(end - start).count();
    printReport(res);
}

static vector<Question*> pickAll(Bank& bank) {
    vector<Question*> v;
    for (auto& q : bank.questions) v.push_back(&q);
    return v;
}

static vector<Question*> pickWrong(Bank& bank, const vector<string>& wrongKeys) {
    vector<Question*> v;
    for (auto& q : bank.questions) {
        if (find(wrongKeys.begin(), wrongKeys.end(), q.key) != wrongKeys.end()) v.push_back(&q);
    }
    return v;
}

static vector<Question*> pickRandom(Bank& bank, int count) {
    vector<Question*> v = pickAll(bank);
    random_device rd;
    mt19937 gen(rd());
    shuffle(v.begin(), v.end(), gen);
    if (count > 0 && static_cast<int>(v.size()) > count) v.resize(static_cast<size_t>(count));
    return v;
}

static void printBankInfo(const Bank& bank) {
    cout << "\n题库文件 " << bank.files << " 个，题目 " << bank.questions.size() << " 道\n";
    if (bank.questions.empty()) {
        cout << "题库是空的。把 .json 放进 exe 同目录的「题库」文件夹。\n";
        return;
    }
    int choices = 0, judges = 0, outputs = 0, fills = 0;
    for (auto& q : bank.questions) {
        if (q.type == QType::Choice) ++choices;
        else if (q.type == QType::Judge) ++judges;
        else if (q.type == QType::Output) ++outputs;
        else ++fills;
    }
    cout << "题型分布：选择题 " << choices << "，判断题 " << judges
         << "，输出预测 " << outputs << "，填空题 " << fills << "\n";

    vector<pair<string, int>> stats;
    for (auto& q : bank.questions) {
        bool hit = false;
        for (auto& s : stats) {
            if (s.first == q.topic) { ++s.second; hit = true; break; }
        }
        if (!hit) stats.push_back({q.topic, 1});
    }
    cout << "知识点分布：\n";
    for (auto& s : stats) cout << "  " << s.first << "  " << s.second << " 题\n";

    if (!bank.warnings.empty()) {
        cout << "解析告警 " << bank.warnings.size() << " 条：\n";
        for (auto& w : bank.warnings) cout << "  ! " << w << "\n";
    } else {
        cout << "解析告警：无，题库格式全部正常。\n";
    }
}

static void showMenu(const string& langName, size_t total, size_t wrongCount, size_t chapters, const AIConfig& ai) {
    cout << "\n========================================\n";
    cout << "        编程新手练习器（题库外置）\n";
    cout << "        当前语言：" << langName << "\n";
    cout << "        题库 " << total << " 题，错题本 " << wrongCount << " 题，教程 "
         << chapters << " 章\n";
    cout << "        AI 辅教：" << (ai.enabled ? (ai.provider + " · " + ai.model) : "已关闭") << "\n";
    cout << "========================================\n";
    cout << "  1. 顺序练习（全部题目）\n";
    cout << "  2. 随机抽题（10 题）\n";
    cout << "  3. 错题重刷\n";
    cout << "  4. 查看错题清单\n";
    cout << "  5. 清空错题本\n";
    cout << "  6. 重新加载题库\n";
    cout << "  7. 题库概览\n";
    cout << "  8. 学习模式（内置教程，可问 AI）\n";
    cout << "  9. AI 辅教设置\n";
    cout << "  L. 切换语言\n";
    cout << "  0. 退出\n";
    cout << "----------------------------------------\n";
    cout << "请选择：";
}

// 取 exe 所在目录：走宽字符 API，避免中文路径（如桌面上的「C++练习器」）在窄字符转换里失效
static fs::path exeDirPath() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0) return fs::current_path();
    fs::path p(buf, buf + n);
    return p.parent_path();
}

// ---------- 学习模式：内置教程 ----------

struct Chapter {
    string title;
    string source;
    string body;
};

static vector<string> splitLines(const string& s) {
    vector<string> out;
    stringstream ss(s);
    string line;
    while (getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

static vector<Chapter> loadChapters(const fs::path& dir) {
    vector<Chapter> list;
    if (!fs::exists(dir)) return list;

    vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        string ext = e.path().extension().string();
        for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ext == ".txt" || ext == ".md") files.push_back(e.path());
    }
    sort(files.begin(), files.end());

    for (auto& f : files) {
        string content;
        if (!readTextFile(f, content)) continue;
        vector<string> lines = splitLines(content);
        Chapter ch;
        size_t i = 0;
        if (!lines.empty() && !lines[i].empty() && lines[i][0] == '#') {
            ch.title = trim(lines[i].substr(1));
            ++i;
        } else {
            ch.title = f.stem().string();
        }
        if (i < lines.size() && lines[i].rfind("来源", 0) == 0) {
            ch.source = trim(lines[i]);
            ++i;
        }
        while (i < lines.size() && lines[i].find("-----") == 0) ++i;
        string body;
        for (; i < lines.size(); ++i) body += lines[i] + "\n";
        ch.body = trim(body);
        if (ch.body.empty()) continue;
        list.push_back(ch);
    }
    return list;
}

static bool readChapter(const Chapter& ch) {
    vector<string> lines = splitLines(ch.body);
    const size_t PAGE = 18;
    size_t pos = 0;

    cout << "\n\n========== " << ch.title << " ==========\n";
    if (!ch.source.empty()) cout << ch.source << "\n\n";

    while (pos < lines.size()) {
        size_t stop = min(pos + PAGE, lines.size());
        for (size_t i = pos; i < stop; ++i) cout << lines[i] << "\n";
        pos = stop;
        if (pos >= lines.size()) break;
        cout << "\n-- 回车继续，q 返回 -- ";
        string in;
        if (!getline(cin, in)) return false;
        if (!in.empty() && (in[0] == 'q' || in[0] == 'Q')) return true;
    }
    cout << "\n-- 本章读完 --\n";
    return true;
}

// ---------- AI 辅教 ----------

static const char* AI_CONFIG_NAME = "ai.json";

static string defaultAIConfigText() {
    return
        "// AI 辅教配置：改完保存，重开程序生效。用不到就保持 enabled = false。\n"
        "{\n"
        "  // ollama：本地模型，预置端口 11434（本机内存不够就别开）；openai：任何兼容 OpenAI 接口的服务\n"
        "  \"provider\": \"ollama\",\n"
        "  \"base_url\": \"http://127.0.0.1:11434\",\n"
        "  \"model\": \"qwen2.5:7b\",\n"
        "  \"api_key\": \"\",\n"
        "  \"timeout_sec\": 15,\n"
        "  // 发给 AI 的教程原文长度上限，太大既慢又费钱\n"
        "  \"context_chars\": 1200,\n"
        "  \"enabled\": true\n"
        "}\n";
}

static AIConfig loadAIConfig(const fs::path& path) {
    AIConfig cfg;
    if (!fs::exists(path)) {
        ofstream out(path, ios::binary);
        const string text = defaultAIConfigText();
        out.write(text.data(), static_cast<streamsize>(text.size()));
        return cfg;
    }
    string content;
    if (!readTextFile(path, content)) return cfg;
    JParser parser(content);
    JNode root;
    if (!parser.parse(root) || root.kind != JNode::Obj) return cfg;

    if (const JNode* v = root.get("provider")) cfg.provider = nodeText(v);
    if (const JNode* v = root.get("base_url")) cfg.baseUrl = nodeText(v);
    if (const JNode* v = root.get("model")) cfg.model = nodeText(v);
    if (const JNode* v = root.get("api_key")) cfg.apiKey = nodeText(v);
    if (const JNode* v = root.get("timeout_sec")) cfg.timeoutSec = static_cast<int>(v->num);
    if (const JNode* v = root.get("context_chars")) cfg.contextChars = static_cast<int>(v->num);
    if (const JNode* v = root.get("enabled")) cfg.enabled = v->b;
    if (cfg.provider.empty()) cfg.provider = "ollama";
    if (cfg.baseUrl.empty()) cfg.baseUrl = "http://127.0.0.1:11434";
    if (cfg.timeoutSec <= 0) cfg.timeoutSec = 15;
    if (cfg.contextChars <= 0) cfg.contextChars = 1200;
    return cfg;
}

static wstring utf8ToWide(const string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

static string wideToUtf8(const wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// ---------- 多语言（科目）支持 ----------

struct LangEntry {
    string name;      // 显示名，取目录名
    fs::path bankDir; // 题库目录
    fs::path learnDir;// 学习目录
};

static bool dirHasQuestions(const fs::path& dir) {
    if (!fs::exists(dir) || !fs::is_directory(dir)) return false;
    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        string ext = e.path().extension().string();
        for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ext == ".json" || ext == ".txt") return true;
    }
    return false;
}

static fs::path resolveLearnDir(const fs::path& learnRoot, const string& lang) {
    fs::path p = learnRoot / utf8ToWide(lang);
    if (fs::exists(p) && fs::is_directory(p)) return p;
    return learnRoot;
}

// 题库/<语言>/ 一门语言一个子目录；也兼容把题目直接放在 题库/ 根目录（当作 C++）
static vector<LangEntry> listLanguages(const fs::path& bankRoot, const fs::path& learnRoot) {
    vector<LangEntry> out;
    if (dirHasQuestions(bankRoot)) {
        out.push_back(LangEntry{"C++", bankRoot, resolveLearnDir(learnRoot, "C++")});
    }
    if (fs::exists(bankRoot) && fs::is_directory(bankRoot)) {
        for (auto& e : fs::directory_iterator(bankRoot)) {
            if (!e.is_directory()) continue;
            string name = wideToUtf8(e.path().filename().wstring());
            if (name.empty() || name[0] == '_') continue;
            if (!dirHasQuestions(e.path())) continue;
            out.push_back(LangEntry{name, e.path(), resolveLearnDir(learnRoot, name)});
        }
    }
    return out;
}

static void printLanguages(const vector<LangEntry>& langs) {
    cout << "\n========== 选择语言 ==========\n";
    for (size_t i = 0; i < langs.size(); ++i) {
        Bank probe = loadBank(langs[i].bankDir);
        size_t ch = loadChapters(langs[i].learnDir).size();
        cout << "  " << (i + 1) << ". " << langs[i].name
             << "（" << probe.questions.size() << " 题";
        if (ch > 0) cout << "，教程 " << ch << " 章";
        else cout << "，暂无教程";
        cout << "）\n";
    }
    cout << "  0. 退出\n";
}

// 返回选中的下标；返回 langs.size() 表示退出
static size_t chooseLanguage(const vector<LangEntry>& langs) {
    printLanguages(langs);
    while (true) {
        cout << "请选择：";
        string in;
        if (!getline(cin, in)) return langs.size();
        int n = atoi(trim(in).c_str());
        if (n == 0) return langs.size();
        if (n >= 1 && n <= static_cast<int>(langs.size())) return static_cast<size_t>(n - 1);
        cout << "\n没有这一项。\n";
    }
}

static string jsonEscape(const string& s) {
    string o;
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o.push_back(static_cast<char>(c));
                }
        }
    }
    return o;
}

// 用 WinHTTP 发一个 POST（只用得到这一个动作，够用了）
static bool httpPostJson(const string& url, const string& body,
                         const vector<pair<string, string>>& headers,
                         string& response, string& err, int timeoutSec) {
    wstring wurl = utf8ToWide(url);
    if (wurl.empty()) { err = "地址为空"; return false; }

    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    wchar_t host[512] = {0};
    wchar_t path[4096] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 511;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4095;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        err = "URL 解析失败，检查 ai.json 里的 base_url";
        return false;
    }
    if (uc.dwUrlPathLength == 0) wcscpy(path, L"/");

    const bool https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    HINTERNET session = WinHttpOpen(L"cpp-practice/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { err = "WinHTTP 初始化失败"; return false; }

    const int ms = (timeoutSec > 0 ? timeoutSec : 120) * 1000;
    WinHttpSetTimeouts(session, ms, ms, ms, ms);

    bool ok = false;
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) {
        err = "连不上 " + wideToUtf8(host) + ":" + to_string(uc.nPort) + "（服务没启动或端口不对）";
    } else {
        HINTERNET request = WinHttpOpenRequest(connect, L"POST", path, nullptr,
                                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               https ? WINHTTP_FLAG_SECURE : 0);
        if (!request) {
            err = "创建请求失败";
        } else {
            wstring hdr;
            bool hasType = false;
            for (auto& h : headers) {
                hdr += utf8ToWide(h.first + ": " + h.second) + L"\r\n";
                if (h.first == "Content-Type") hasType = true;
            }
            if (!hasType) hdr += L"Content-Type: application/json; charset=utf-8\r\n";

            BOOL sent = WinHttpSendRequest(request,
                                           hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(),
                                           hdr.empty() ? 0 : static_cast<DWORD>(hdr.size()),
                                           const_cast<char*>(body.data()),
                                           static_cast<DWORD>(body.size()),
                                           static_cast<DWORD>(body.size()), 0);
            if (!sent) {
                err = "发送请求失败（" + to_string(GetLastError()) + "）";
            } else if (!WinHttpReceiveResponse(request, nullptr)) {
                err = "等待响应失败（" + to_string(GetLastError()) + "）";
            } else {
                DWORD status = 0;
                DWORD len = sizeof(status);
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
                response.clear();
                DWORD avail = 0;
                char buf[8192];
                while (WinHttpQueryDataAvailable(request, &avail) && avail > 0) {
                    DWORD got = 0;
                    DWORD want = avail > sizeof(buf) ? static_cast<DWORD>(sizeof(buf)) : avail;
                    if (!WinHttpReadData(request, buf, want, &got) || got == 0) break;
                    response.append(buf, got);
                }
                if (status >= 400) {
                    err = "服务器返回 HTTP " + to_string(status);
                } else if (response.empty()) {
                    err = "响应是空的";
                } else {
                    ok = true;
                }
            }
            WinHttpCloseHandle(request);
        }
        WinHttpCloseHandle(connect);
    }
    WinHttpCloseHandle(session);
    return ok;
}

static string buildChatBody(const AIConfig& cfg, const string& systemPrompt, const string& userPrompt) {
    const string sys = jsonEscape(systemPrompt);
    const string usr = jsonEscape(userPrompt);
    string body = "{\"model\":\"" + jsonEscape(cfg.model) + "\",\"stream\":false,";
    body += "\"messages\":[{\"role\":\"system\",\"content\":\"" + sys + "\"},";
    body += "{\"role\":\"user\",\"content\":\"" + usr + "\"}]";
    if (cfg.provider == "openai" || cfg.provider == "OpenAI") body += ",\"temperature\":0.3";
    body += "}";
    return body;
}

static string chatEndpoint(const AIConfig& cfg) {
    string base = cfg.baseUrl;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (cfg.provider == "openai" || cfg.provider == "OpenAI") {
        return base + "/v1/chat/completions";
    }
    return base + "/api/chat";
}

static bool aiAsk(const AIConfig& cfg, const string& systemPrompt, const string& userPrompt,
                  string& reply, string& err) {
    if (!cfg.enabled) {
        err = "AI 辅教在 ai.json 里被关掉了（enabled = false）";
        return false;
    }
    vector<pair<string, string>> headers;
    if (!cfg.apiKey.empty()) headers.push_back({"Authorization", "Bearer " + cfg.apiKey});

    string response;
    if (!httpPostJson(chatEndpoint(cfg), buildChatBody(cfg, systemPrompt, userPrompt),
                      headers, response, err, cfg.timeoutSec)) {
        return false;
    }

    JParser parser(response);
    JNode root;
    if (!parser.parse(root)) {
        err = "返回内容不是合法 JSON：" + parser.error();
        return false;
    }
    if (const JNode* e = root.get("error")) {
        const JNode* m = e->kind == JNode::Obj ? e->get("message") : e;
        err = "服务端报错：" + nodeText(m);
        return false;
    }

    const JNode* content = nullptr;
    if (const JNode* msg = root.get("message")) content = msg->get("content");      // ollama
    if (!content) {
        if (const JNode* choices = root.get("choices")) {                          // openai
            if (choices->kind == JNode::Arr && !choices->arr.empty()) {
                if (const JNode* msg = choices->arr[0].get("message")) content = msg->get("content");
            }
        }
    }
    if (!content) {
        err = "返回里没有找到回复正文";
        return false;
    }
    reply = nodeText(content);
    return !reply.empty();
}

static const char* TUTOR_SYSTEM =
    "你是一位面向初学者的 C++ 助教。用简体中文回答，说人话，句子短，"
    "一次只讲清一个点，必要时给一行小例子。不要一次塞很多知识点，控制在 200 字以内。";

static void aiSettingsMenu(const fs::path& cfgPath, const fs::path& exeDir) {
    while (true) {
        AIConfig cfg = loadAIConfig(cfgPath);
        cout << "\n========== AI 辅教 ==========\n";
        cout << "  状态：" << (cfg.enabled ? "已启用" : "已关闭") << "\n";
        cout << "  接口：" << cfg.provider << "   地址：" << cfg.baseUrl << "\n";
        cout << "  模型：" << cfg.model << "   超时：" << cfg.timeoutSec << " 秒\n";
        cout << "  配置文件：" << cfgPath.string() << "\n";
        cout << "----------------------------------------\n";
        cout << "  1. 测试连接（发一句「你好」）\n";
        cout << "  2. 自由提问\n";
        cout << "  3. 打开配置文件所在文件夹\n";
        cout << "  0. 返回\n";
        cout << "请选择：";

        string in;
        if (!getline(cin, in)) return;
        int op = atoi(trim(in).c_str());

        if (op == 0) return;
        if (op == 3) {
            ShellExecuteW(nullptr, L"open", exeDir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            cout << "\n已打开文件夹，改完 ai.json 记得回来重进本菜单。\n";
        } else if (op == 1 || op == 2) {
            string question = "你好，用一句话介绍你自己。";
            if (op == 2) {
                cout << "\n你的问题：";
                if (!getline(cin, question)) return;
                if (trim(question).empty()) continue;
            }
            cout << "\n正在请求 " << cfg.model << " @ " << cfg.baseUrl << " …（最长等 "
                 << cfg.timeoutSec << " 秒）\n";
            string reply, err;
            if (aiAsk(cfg, TUTOR_SYSTEM, question, reply, err)) {
                cout << "\n--- AI 回复 ---\n" << reply << "\n";
            } else {
                cout << "\n[没成功] " << err << "\n";
                cout << "提示：本地 Ollama 没装或不在这台机器上属于正常情况；\n";
                cout << "      想用在线服务就把 provider 改成 openai、填 base_url 和 api_key。\n";
            }
        }
    }
}

static void studyMode(const fs::path& dir, const fs::path& cfgPath, const fs::path& exeDir) {
    vector<Chapter> chapters = loadChapters(dir);
    if (chapters.empty()) {
        cout << "\n没有找到教程文件。目录应为：" << dir.string() << "\n";
        return;
    }
    AIConfig cfg = loadAIConfig(cfgPath);

    while (true) {
        cout << "\n========== 学习模式 ==========\n";
        for (size_t i = 0; i < chapters.size(); ++i) {
            cout << "  " << (i + 1) << ". " << chapters[i].title << "\n";
        }
        cout << "  0. 返回主菜单\n请选择章节：";

        string in;
        if (!getline(cin, in)) return;
        int n = atoi(trim(in).c_str());
        if (n == 0) return;
        if (n < 1 || n > static_cast<int>(chapters.size())) {
            cout << "\n没有这一章。\n";
            continue;
        }

        Chapter& ch = chapters[static_cast<size_t>(n - 1)];
        if (!readChapter(ch)) return;

        while (true) {
            cout << "\n  1. 再看一遍   2. 问 AI 老师   3. 换一章   0. 返回主菜单\n请选择：";
            string op;
            if (!getline(cin, op)) return;
            string o = trim(op);

            if (o == "1") {
                readChapter(ch);
            } else if (o == "2") {
                cout << "\n你想问什么？（直接回车放弃）：";
                string q;
                if (!getline(cin, q)) return;
                q = trim(q);
                if (q.empty()) continue;

                string ctx = ch.body;
                if (static_cast<int>(ctx.size()) > cfg.contextChars) {
                    size_t cut = static_cast<size_t>(cfg.contextChars);
                    while (cut > 0 && (static_cast<unsigned char>(ctx[cut]) & 0xC0) == 0x80) --cut;
                    ctx = ctx.substr(0, cut) + "…";
                }
                string prompt = "我正在学《" + ch.title + "》，教程原文如下：\n" + ctx +
                                "\n\n我的问题：" + q;
                cout << "\n正在问 " << cfg.model << " …（最长等 " << cfg.timeoutSec << " 秒）\n";
                string reply, err;
                if (aiAsk(cfg, TUTOR_SYSTEM, prompt, reply, err)) {
                    cout << "\n--- AI 老师 ---\n" << reply << "\n";
                } else {
                    cout << "\n[没成功] " << err << "\n"
                         << "先按 0 回主菜单，进「9. AI 辅教」看看配置，或直接问我（豆包）也行。\n";
                }
            } else if (o == "3") {
                break;
            } else if (o == "0") {
                return;
            }
        }
        (void)exeDir;
    }
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    fs::path exeDir;
    try {
        exeDir = exeDirPath();
        if (exeDir.empty()) exeDir = fs::current_path();
    } catch (...) {
        exeDir = fs::current_path();
    }
    const fs::path bankRoot = exeDir / L"题库";
    const fs::path learnRoot = exeDir / L"学习";
    const fs::path cfgPath = exeDir / AI_CONFIG_NAME;

    vector<string> args;
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
    string mode;
    string langArg;
    int randCount = 10;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--lang" && i + 1 < args.size()) {
            langArg = args[i + 1];
            ++i;
            continue;
        }
        if (mode.empty()) {
            mode = args[i];
            if (mode == "--random" && i + 1 < args.size()) {
                randCount = atoi(args[i + 1].c_str());
                ++i;
            }
        }
    }

    vector<LangEntry> langs = listLanguages(bankRoot, learnRoot);
    if (langs.empty()) {
        langs.push_back(LangEntry{"未配置", bankRoot, learnRoot});
    }

    if (langArg == "list") {
        printLanguages(langs);
        return 0;
    }

    size_t idx = 0;
    if (!langArg.empty()) {
        bool found = false;
        for (size_t i = 0; i < langs.size(); ++i) {
            if (langs[i].name == langArg) { idx = i; found = true; break; }
        }
        if (!found) {
            cout << "没有这门语言：" << langArg << "\n";
            printLanguages(langs);
            return 2;
        }
    }

    const bool batchMode = (mode == "--list" || mode == "--check" || mode == "--all" ||
                            mode == "--random" || mode == "--wrong");
    bool needSelect = (!batchMode && langs.size() > 1 && langArg.empty());

    while (true) {
        LangEntry lang = langs[idx];
        Bank bank = loadBank(lang.bankDir);
        vector<string> wrongKeys = loadWrongKeys();

        if (mode == "--list" || mode == "--check") {
            cout << "语言：" << lang.name << "\n";
            cout << "题库目录：" << lang.bankDir.string() << "\n";
            printBankInfo(bank);
            if (mode == "--list") {
                cout << "\n题目清单：\n";
                for (size_t i = 0; i < bank.questions.size(); ++i) {
                    auto& q = bank.questions[i];
                    string head = q.text.substr(0, 40);
                    cout << "  " << (i + 1) << ". [" << typeName(q.type) << "/" << q.topic << "] "
                         << head << (q.text.size() > 40 ? "…" : "") << "\n";
                }
            }
            return bank.questions.empty() ? 1 : 0;
        }

        if (bank.questions.empty()) {
            cout << "没找到题目，题库目录应为：" << lang.bankDir.string() << "\n";
            cout << "（学习模式不受影响，可以先去看教程）\n";
        }

        if (mode == "--all")    { runSet(pickAll(bank), wrongKeys); return 0; }
        if (mode == "--random") { runSet(pickRandom(bank, randCount), wrongKeys); return 0; }
        if (mode == "--wrong") {
            auto list = pickWrong(bank, wrongKeys);
            if (list.empty()) { cout << "错题本是空的。\n"; return 0; }
            runSet(list, wrongKeys);
            return 0;
        }

        if (needSelect) {
            needSelect = false;
            size_t pickIdx = chooseLanguage(langs);
            if (pickIdx == langs.size()) {
                cout << "\n再见，记得多敲代码。\n";
                return 0;
            }
            idx = pickIdx;
            continue;
        }

        bool backToLang = false;
        while (true) {
            AIConfig aiNow = loadAIConfig(cfgPath);
            size_t chapterCount = loadChapters(lang.learnDir).size();
            showMenu(lang.name, bank.questions.size(), wrongKeys.size(), chapterCount, aiNow);

            string line;
            if (!getline(cin, line)) return 0;
            string choice = trim(line);

            if (choice == "0") {
                cout << "\n再见，记得多敲代码。\n";
                return 0;
            } else if (choice == "1") {
                runSet(pickAll(bank), wrongKeys);
            } else if (choice == "2") {
                runSet(pickRandom(bank, 10), wrongKeys);
            } else if (choice == "3") {
                auto list = pickWrong(bank, wrongKeys);
                if (list.empty()) cout << "\n错题本是空的，先去练几道吧。\n";
                else runSet(list, wrongKeys);
            } else if (choice == "4") {
                if (wrongKeys.empty()) {
                    cout << "\n错题本是空的。\n";
                } else {
                    auto list = pickWrong(bank, wrongKeys);
                    cout << "\n错题 " << list.size() << " 道：\n";
                    for (auto* q : list) {
                        string head = q->text.substr(0, 50);
                        cout << "  [" << typeName(q->type) << "/" << q->topic << "] "
                             << head << (q->text.size() > 50 ? "…" : "") << "\n";
                    }
                    size_t stale = wrongKeys.size() - list.size();
                    if (stale > 0) cout << "  （另有 " << stale << " 条错题记录在当前题库里找不到，可能题目被删改了）\n";
                }
            } else if (choice == "5") {
                wrongKeys.clear();
                saveWrongKeys(wrongKeys);
                cout << "\n错题本已清空。\n";
            } else if (choice == "6") {
                bank = loadBank(lang.bankDir);
                cout << "\n题库已重新加载：" << bank.questions.size() << " 题。\n";
                if (!bank.warnings.empty()) {
                    cout << "解析告警：\n";
                    for (auto& w : bank.warnings) cout << "  ! " << w << "\n";
                }
            } else if (choice == "7") {
                cout << "语言：" << lang.name << "\n题库目录：" << lang.bankDir.string() << "\n";
                printBankInfo(bank);
            } else if (choice == "8") {
                studyMode(lang.learnDir, cfgPath, exeDir);
            } else if (choice == "9") {
                aiSettingsMenu(cfgPath, exeDir);
            } else if (choice == "L" || choice == "l") {
                backToLang = true;
                break;
            } else {
                cout << "\n没有这个选项，请输入 0-9 或 L。\n";
            }
        }

        if (backToLang) {
            if (langs.size() <= 1) {
                cout << "\n只配置了一门语言，先在 题库\\ 下多放几个语言目录吧。\n";
            } else {
                size_t pickIdx = chooseLanguage(langs);
                if (pickIdx == langs.size()) {
                    cout << "\n再见，记得多敲代码。\n";
                    return 0;
                }
                idx = pickIdx;
            }
        }
    }
    return 0;
}
