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

// ================= 图形界面（Win32 原生） =================

struct Chapter {
    std::string title;
    std::string source;
    std::string body;
};

struct Lang {
    std::string name;
    fs::path bankDir;
    fs::path learnDir;
};

struct Gui {
    fs::path exeDir;
    std::vector<Lang> langs;
    int langIdx = 0;
    Bank bank;
    std::vector<Question*> order;
    size_t cur = 0;
    std::vector<std::string> wrongKeys;
    int right = 0;
    int wrong = 0;
    bool answered = false;
    bool finished = false;
    std::vector<Chapter> chapters;
    bool studyView = false;
    AIConfig ai;
};

static Gui app;

enum {
    ID_LANG = 101, ID_SEQ, ID_RAND, ID_WRONG, ID_STUDY, ID_BACK,
    ID_OPT1, ID_OPT2, ID_OPT3, ID_OPT4,
    ID_ANS, ID_SUBMIT, ID_NEXT, ID_AI,
    ID_STATUS, ID_QUESTION, ID_INFO,
    ID_CHAPLIST, ID_READER
};

static HWND g_lang, g_seq, g_rand, g_wrongBtn, g_study, g_back;
static HWND g_opt[4];
static HWND g_ans, g_submit, g_nextBtn, g_ai;
static HWND g_status, g_question, g_info;
static HWND g_chapList, g_reader;

static HFONT g_font, g_fontBold, g_fontQ;
static int g_dpi = 96;
static HINSTANCE g_inst;

static int S(int v) { return MulDiv(v, g_dpi, 96); }

static void setText(HWND h, const std::string& utf8) {
    if (!h) return;
    // 编辑框只认 \r\n，单独一个 \n 会被吞掉，显示时直接粘成一行
    std::string crlf;
    crlf.reserve(utf8.size() + 16);
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\n' && (i == 0 || utf8[i - 1] != '\r')) crlf += "\r\n";
        else crlf += utf8[i];
    }
    SetWindowTextW(h, utf8ToWide(crlf).c_str());
}

static fs::path selfDir() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (n == 0) return fs::current_path();
    return fs::path(std::wstring(buf, n)).parent_path();
}

static bool dirHasQ(const fs::path& dir) {
    if (!fs::exists(dir) || !fs::is_directory(dir)) return false;
    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        std::string ext = e.path().extension().string();
        for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ext == ".json" || ext == ".txt") return true;
    }
    return false;
}

static std::vector<Lang> scanLangs(const fs::path& root) {
    std::vector<Lang> out;
    if (!fs::exists(root) || !fs::is_directory(root)) return out;
    const fs::path learnRoot = root.parent_path() / L"学习";
    for (auto& e : fs::directory_iterator(root)) {
        if (!e.is_directory()) continue;
        std::string name = wideToUtf8(e.path().filename().wstring());
        if (name.empty() || name[0] == '_') continue;
        if (!dirHasQ(e.path())) continue;
        Lang l;
        l.name = name;
        l.bankDir = e.path();
        fs::path lp = learnRoot / e.path().filename();
        l.learnDir = (fs::exists(lp) && fs::is_directory(lp)) ? lp : learnRoot;
        out.push_back(l);
    }
    std::sort(out.begin(), out.end(), [](const Lang& a, const Lang& b) { return a.name < b.name; });
    return out;
}

static std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

static std::vector<Chapter> loadChapters(const fs::path& dir) {
    std::vector<Chapter> list;
    if (!fs::exists(dir) || !fs::is_directory(dir)) return list;
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        std::string ext = e.path().extension().string();
        for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (ext == ".txt" || ext == ".md") files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    for (auto& f : files) {
        std::string content;
        if (!readTextFile(f, content)) continue;
        std::vector<std::string> lines = splitLines(content);
        Chapter ch;
        size_t i = 0;
        if (!lines.empty() && !lines[0].empty() && lines[0][0] == '#') {
            ch.title = trim(lines[0].substr(1));
            i = 1;
        } else {
            ch.title = wideToUtf8(f.stem().wstring());
        }
        if (i < lines.size() && lines[i].rfind("来源", 0) == 0) {
            ch.source = trim(lines[i]);
            ++i;
        }
        while (i < lines.size() && lines[i].find("-----") == 0) ++i;
        std::string body;
        for (; i < lines.size(); ++i) body += lines[i] + "\n";
        ch.body = trim(body);
        if (ch.body.empty()) continue;
        list.push_back(ch);
    }
    return list;
}

static void updateStatus() {
    if (app.langs.empty()) {
        setText(g_status, "没有找到题库，请检查 题库\\ 目录");
        return;
    }
    const Lang& l = app.langs[static_cast<size_t>(app.langIdx)];
    std::string st = l.name + "   题库 " + std::to_string(app.bank.questions.size()) + " 题";
    st += "   错题 " + std::to_string(app.wrongKeys.size()) + " 条";
    st += "   教程 " + std::to_string(app.chapters.size()) + " 章";
    if (!app.order.empty()) {
        st += "   ｜ 进度 " + std::to_string(app.cur + (app.finished ? 0 : 1)) + "/" +
              std::to_string(app.order.size());
        st += "   对 " + std::to_string(app.right) + "  错 " + std::to_string(app.wrong);
    }
    setText(g_status, st);
}

static void layout(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    const int Wc = rc.right, Hc = rc.bottom;
    const int pad = S(12);
    const int bh = S(30);
    const int top = S(10);

    int x = pad;
    SetWindowPos(g_lang, nullptr, x, top, S(150), S(240), SWP_NOZORDER);
    x += S(162);
    const int bw = S(104);
    SetWindowPos(g_seq, nullptr, x, top, bw, bh, SWP_NOZORDER);       x += bw + S(8);
    SetWindowPos(g_rand, nullptr, x, top, bw, bh, SWP_NOZORDER);      x += bw + S(8);
    SetWindowPos(g_wrongBtn, nullptr, x, top, bw, bh, SWP_NOZORDER);  x += bw + S(8);
    SetWindowPos(g_study, nullptr, x, top, bw, bh, SWP_NOZORDER);     x += bw + S(8);
    SetWindowPos(g_back, nullptr, x, top, bw, bh, SWP_NOZORDER);

    int y = top + bh + S(8);
    SetWindowPos(g_status, nullptr, pad, y, Wc - 2 * pad, S(22), SWP_NOZORDER);
    y += S(28);

    if (app.studyView) {
        const int listW = S(220);
        SetWindowPos(g_chapList, nullptr, pad, y, listW, Hc - y - pad, SWP_NOZORDER);
        SetWindowPos(g_reader, nullptr, pad + listW + S(10), y,
                     Wc - (2 * pad + listW + S(10)), Hc - y - pad, SWP_NOZORDER);
        return;
    }

    const int qh = S(120);
    SetWindowPos(g_question, nullptr, pad, y, Wc - 2 * pad, qh, SWP_NOZORDER);
    y += qh + S(8);

    const int rh = S(28);
    for (int i = 0; i < 4; ++i) {
        SetWindowPos(g_opt[i], nullptr, pad, y, Wc - 2 * pad, rh, SWP_NOZORDER);
        y += rh + S(4);
    }

    const int btnW = S(72);
    const int rightBlock = btnW * 2 + S(18);
    SetWindowPos(g_ans, nullptr, pad, y, Wc - 2 * pad - rightBlock, rh, SWP_NOZORDER);
    SetWindowPos(g_submit, HWND_TOP, Wc - pad - btnW * 2 - S(8), y, btnW, rh, SWP_SHOWWINDOW);
    SetWindowPos(g_nextBtn, HWND_TOP, Wc - pad - btnW, y, btnW, rh, SWP_SHOWWINDOW);
    InvalidateRect(g_submit, nullptr, TRUE);
    InvalidateRect(g_nextBtn, nullptr, TRUE);
    SetWindowPos(g_ai, nullptr, pad, y + rh + S(6), S(140), rh, SWP_NOZORDER);
    y += rh + S(6) + rh + S(8);

    int infoH = Hc - y - pad;
    if (infoH < S(70)) infoH = S(70);
    SetWindowPos(g_info, nullptr, pad, y, Wc - 2 * pad, infoH, SWP_NOZORDER);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static void showPanel(HWND hwnd) {
    const BOOL practice = app.studyView ? FALSE : TRUE;
    ShowWindow(g_question, practice);
    ShowWindow(g_submit, practice);
    ShowWindow(g_nextBtn, practice);
    ShowWindow(g_ai, practice);
    ShowWindow(g_ans, practice);
    if (practice) {
        const Question* q = (app.order.empty() || app.cur >= app.order.size()) ? nullptr : app.order[app.cur];
        const bool needEdit = q && (q->type == QType::Fill || q->type == QType::Output);
        ShowWindow(g_ans, needEdit ? TRUE : FALSE);
    }
    for (int i = 0; i < 4; ++i) ShowWindow(g_opt[i], FALSE);  // 由 showCurrent 决定显示几个
    for (int i = 0; i < 4; ++i) {
        if (!practice) ShowWindow(g_opt[i], FALSE);
    }
    ShowWindow(g_chapList, app.studyView ? TRUE : FALSE);
    ShowWindow(g_reader, app.studyView ? TRUE : FALSE);
    ShowWindow(g_back, app.studyView ? TRUE : FALSE);
    layout(hwnd);
    InvalidateRect(hwnd, nullptr, TRUE);
}

static void refreshLangCombo() {
    SendMessageW(g_lang, CB_RESETCONTENT, 0, 0);
    for (auto& l : app.langs) {
        SendMessageW(g_lang, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(utf8ToWide(l.name).c_str()));
    }
    if (!app.langs.empty()) SendMessageW(g_lang, CB_SETCURSEL, static_cast<WPARAM>(app.langIdx), 0);
}

static void reloadBank(HWND hwnd) {
    app.bank = Bank();
    app.order.clear();
    app.cur = 0;
    app.right = 0;
    app.wrong = 0;
    app.answered = false;
    app.finished = false;

    if (app.langs.empty()) {
        setText(g_status, "没有找到题库");
        setText(g_question, "题库目录为空。\n\n请把 .json 题库放到 exe 同目录的 题库\\<语言>\\ 下。");
        setText(g_info, "示例：题库\\Python\\01-基础语法.json");
        return;
    }
    const Lang& l = app.langs[static_cast<size_t>(app.langIdx)];
    app.bank = loadBank(l.bankDir);
    app.chapters = loadChapters(l.learnDir);
    app.wrongKeys = loadWrongKeys();

    if (app.bank.questions.empty()) {
        setText(g_question, "这门语言的题库是空的。\n\n目录：" + wideToUtf8(l.bankDir.wstring()));
        setText(g_info, "往这个目录放 json 文件即可，不用重新编译。");
    } else {
        setText(g_question, "题库已就绪，点上方「重新开始」按顺序刷。");
        std::string info = "题库 " + std::to_string(app.bank.questions.size()) + " 题";
        if (!app.bank.warnings.empty()) {
            info += "\n\n解析告警：\n";
            for (auto& w : app.bank.warnings) info += "  ! " + w + "\n";
        }
        setText(g_info, info);
    }
    updateStatus();
    (void)hwnd;
}

// 渲染当前题
static void showCurrent(HWND hwnd) {
    if (app.order.empty() || app.cur >= app.order.size()) return;
    const Question& q = *app.order[app.cur];
    app.answered = false;

    setText(g_question, "第 " + std::to_string(app.cur + 1) + "/" + std::to_string(app.order.size()) +
                            " 题   【" + typeName(q.type) + " · " + q.topic + "】\n\n" + q.text);

    for (int i = 0; i < 4; ++i) {
        SendMessageW(g_opt[i], BM_SETCHECK, BST_UNCHECKED, 0);
        ShowWindow(g_opt[i], FALSE);
    }

    const bool isChoice = (q.type == QType::Choice);
    const bool isJudge = (q.type == QType::Judge);
    int n = 0;
    if (isChoice) n = static_cast<int>(q.options.size());
    else if (isJudge) n = 2;

    for (int i = 0; i < n && i < 4; ++i) {
        std::string label;
        if (isChoice) {
            label = std::string(1, static_cast<char>('A' + i)) + ".  " + q.options[static_cast<size_t>(i)];
        } else {
            label = (i == 0) ? "对（正确）" : "错（错误）";
        }
        SetWindowTextW(g_opt[i], utf8ToWide(label).c_str());
        ShowWindow(g_opt[i], TRUE);
    }

    const bool needEdit = !isChoice && !isJudge;
    ShowWindow(g_ans, needEdit ? TRUE : FALSE);
    SetWindowTextW(g_ans, L"");
    EnableWindow(g_submit, TRUE);
    EnableWindow(g_nextBtn, TRUE);
    setText(g_info, needEdit ? "在输入框里写答案，回车或点「提交」。"
                             : "选一个选项，然后点「提交」。");
    layout(hwnd);
    SetFocus(needEdit ? g_ans : (n > 0 ? g_opt[0] : g_submit));
    updateStatus();
}

static void startSet(HWND hwnd, int mode) {  // 0 顺序 1 随机 2 错题
    if (app.bank.questions.empty()) {
        MessageBoxW(hwnd, L"这门语言的题库是空的。", L"提示", MB_ICONINFORMATION);
        return;
    }
    app.order.clear();
    if (mode == 2) {
        for (auto& q : app.bank.questions) {
            if (std::find(app.wrongKeys.begin(), app.wrongKeys.end(), q.key) != app.wrongKeys.end())
                app.order.push_back(&q);
        }
        if (app.order.empty()) {
            MessageBoxW(hwnd, L"错题本是空的，先去练几题吧。", L"提示", MB_ICONINFORMATION);
            return;
        }
    } else {
        for (auto& q : app.bank.questions) app.order.push_back(&q);
        if (mode == 1) {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::shuffle(app.order.begin(), app.order.end(), gen);
            if (app.order.size() > 10) app.order.resize(10);
        }
    }
    app.cur = 0;
    app.right = 0;
    app.wrong = 0;
    app.finished = false;
    showCurrent(hwnd);
}

static void submitAnswer(HWND hwnd) {
    (void)hwnd;
    if (app.finished || app.answered || app.order.empty() || app.cur >= app.order.size()) return;
    const Question& q = *app.order[app.cur];
    std::string input;

    if (q.type == QType::Choice || q.type == QType::Judge) {
        int picked = -1;
        for (int i = 0; i < 4; ++i) {
            if (SendMessageW(g_opt[i], BM_GETCHECK, 0, 0) == BST_CHECKED) {
                picked = i;
                break;
            }
        }
        if (picked < 0) {
            setText(g_info, "还没选呢，选一个再提交。");
            return;
        }
        if (q.type == QType::Choice) {
            input = std::string(1, static_cast<char>('A' + picked));
        } else {
            input = (picked == 0) ? "对" : "错";
        }
    } else {
        wchar_t buf[1024] = {0};
        GetWindowTextW(g_ans, buf, 1023);
        input = wideToUtf8(std::wstring(buf));
        if (trim(input).empty()) {
            setText(g_info, "输入框是空的。");
            return;
        }
    }

    const bool ok = checkAnswer(q, input);
    app.answered = true;
    if (ok) {
        ++app.right;
        removeKey(app.wrongKeys, q.key);
    } else {
        ++app.wrong;
        addKey(app.wrongKeys, q.key);
    }
    saveWrongKeys(app.wrongKeys);

    std::string info;
    info += ok ? "✔ 答对了" : "✘ 答错了";
    info += "    你的答案：" + input + "    正确答案：" + q.answer + "\n\n";
    if (!q.explain.empty()) info += "解析：" + q.explain + "\n";
    info += "\n点「下一题」继续（也可以直接按回车）。";
    setText(g_info, info);
    updateStatus();
    SetFocus(g_nextBtn);
}

static void nextQuestion(HWND hwnd) {
    if (app.order.empty()) return;
    if (!app.answered) {
        int rc = MessageBoxW(hwnd, L"这题还没作答，直接跳过？", L"确认", MB_YESNO | MB_ICONQUESTION);
        if (rc != IDYES) return;
    }
    if (app.cur + 1 >= app.order.size()) {
        app.finished = true;
        int total = app.right + app.wrong;
        double rate = total > 0 ? (app.right * 100.0 / total) : 0.0;
        std::ostringstream os;
        os << "本轮结束：共 " << total << " 题，答对 " << app.right << "，答错 " << app.wrong << "\n\n";
        os << "正确率 " << static_cast<int>(rate + 0.5) << "%\n\n";
        if (rate >= 90) os << "评价：基础很扎实，可以换一门语言试试。";
        else if (rate >= 70) os << "评价：不错，把错题再过一遍就稳了。";
        else if (rate >= 50) os << "评价：及格线附近，建议点「重做错题」。";
        else os << "评价：别急，去「学习模式」把这一章再看一遍。";
        setText(g_question, os.str());
        setText(g_info, "想再来一轮就点「从头再刷」或「随机 10 题」。");
        EnableWindow(g_submit, FALSE);
        EnableWindow(g_nextBtn, FALSE);
        updateStatus();
        return;
    }
    ++app.cur;
    showCurrent(hwnd);
}

static void fillChapterList() {
    SendMessageW(g_chapList, LB_RESETCONTENT, 0, 0);
    for (auto& c : app.chapters) {
        SendMessageW(g_chapList, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(utf8ToWide(c.title).c_str()));
    }
}

static void showChapter(int idx) {
    if (idx < 0 || idx >= static_cast<int>(app.chapters.size())) return;
    const Chapter& c = app.chapters[static_cast<size_t>(idx)];
    std::string text;
    if (!c.source.empty()) text += c.source + "\n\n";
    text += c.body;
    setText(g_reader, text);
}

static void enterStudy(HWND hwnd) {
    app.studyView = true;
    fillChapterList();
    if (!app.chapters.empty()) {
        SendMessageW(g_chapList, LB_SETCURSEL, 0, 0);
        showChapter(0);
        setText(g_info, "左边选章节，右边读正文。想回练习点顶部「返回练习」。");
    } else {
        setText(g_reader, "这门语言还没有教程。\n\n把 txt 放到 学习\\<语言>\\ 下即可，"
                          "第一行写 # 标题，第二行写 来源：...，之后是正文。");
    }
    showPanel(hwnd);
    SetFocus(g_chapList);
}

static void askAI(HWND hwnd) {
    if (app.order.empty() || app.cur >= app.order.size()) {
        MessageBoxW(hwnd, L"先做一道题，再问 AI。", L"提示", MB_ICONINFORMATION);
        return;
    }
    app.ai = loadAIConfig(app.exeDir / AI_CONFIG_NAME);
    if (!app.ai.enabled) {
        MessageBoxW(hwnd, L"AI 辅教没开：exe 同目录的 ai.json 里把 enabled 改成 true，"
                          L"并填好 base_url / model / api_key。", L"AI 未启用", MB_ICONINFORMATION);
        return;
    }
    const Question& q = *app.order[app.cur];
    std::string prompt = "题目：" + q.text + "\n";
    if (!q.options.empty()) {
        for (size_t i = 0; i < q.options.size(); ++i) {
            prompt += std::string(1, static_cast<char>('A' + i)) + ". " + q.options[i] + "\n";
        }
    }
    prompt += "正确答案：" + q.answer + "\n";
    if (!q.explain.empty()) prompt += "已有解析：" + q.explain + "\n";
    prompt += "\n请用初学者能懂的话讲清楚这题为什么是这个答案，并指出最容易踩的坑。";

    setText(g_info, "正在问 " + app.ai.model + " …（最长等 " + std::to_string(app.ai.timeoutSec) + " 秒）");
    UpdateWindow(g_info);
    std::string reply, err;
    if (aiAsk(app.ai, TUTOR_SYSTEM, prompt, reply, err)) {
        setText(g_info, "AI 讲解：\n\n" + reply);
    } else {
        setText(g_info, "AI 没成功：" + err + "\n\n检查 ai.json：provider / base_url / model / api_key / enabled。");
    }
}

static HWND g_main = nullptr;   // 主窗口句柄，控件统一挂它下面

static HWND mk(const wchar_t* cls, const wchar_t* text, DWORD style, int id, HFONT f) {
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | style, 0, 0, 10, 10, g_main,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
    if (h && f) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    return h;
}

static void createControls(HWND hwnd) {
    g_lang = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST |
                                 WS_VSCROLL, 0, 0, 100, 200, hwnd,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LANG)), g_inst, nullptr);

    g_seq      = mk(L"BUTTON", L"从头再刷", WS_VISIBLE | BS_PUSHBUTTON, ID_SEQ, g_fontBold);
    g_rand     = mk(L"BUTTON", L"随机 10 题", WS_VISIBLE | BS_PUSHBUTTON, ID_RAND, g_fontBold);
    g_wrongBtn = mk(L"BUTTON", L"重做错题", WS_VISIBLE | BS_PUSHBUTTON, ID_WRONG, g_fontBold);
    g_study    = mk(L"BUTTON", L"学习模式", WS_VISIBLE | BS_PUSHBUTTON, ID_STUDY, g_fontBold);
    g_back     = mk(L"BUTTON", L"返回练习", BS_PUSHBUTTON, ID_BACK, g_fontBold);

    g_status   = mk(L"STATIC", L"", WS_VISIBLE | SS_LEFT, ID_STATUS, g_font);
    g_question = mk(L"STATIC", L"", WS_VISIBLE | SS_LEFT, ID_QUESTION, g_fontQ);
    g_info     = mk(L"EDIT", L"", WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_READONLY |
                                   ES_AUTOVSCROLL | WS_VSCROLL, ID_INFO, g_font);

    for (int i = 0; i < 4; ++i) {
        g_opt[i] = mk(L"BUTTON", L"", BS_AUTORADIOBUTTON | WS_GROUP, ID_OPT1 + i, g_font);
    }
    g_ans    = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, ID_ANS, g_font);
    g_submit = mk(L"BUTTON", L"提交", WS_VISIBLE | BS_DEFPUSHBUTTON, ID_SUBMIT, g_fontBold);
    g_nextBtn= mk(L"BUTTON", L"下一题", WS_VISIBLE | BS_PUSHBUTTON, ID_NEXT, g_fontBold);
    g_ai     = mk(L"BUTTON", L"问 AI 讲解", WS_VISIBLE | BS_PUSHBUTTON, ID_AI, g_fontBold);

    g_chapList = mk(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, ID_CHAPLIST, g_font);
    g_reader   = mk(L"EDIT", L"", WS_BORDER | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL |
                                   WS_VSCROLL, ID_READER, g_font);

    for (auto h : {g_lang, g_seq, g_rand, g_wrongBtn, g_study, g_back, g_status, g_question,
                   g_info, g_ans, g_submit, g_nextBtn, g_ai, g_chapList, g_reader}) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    }
    SendMessageW(g_seq, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_rand, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_wrongBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_study, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_back, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_submit, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_nextBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_ai, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
    SendMessageW(g_question, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontQ), TRUE);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_main = hwnd;
            g_dpi = 96;
            HDC dc = GetDC(hwnd);
            if (dc) {
                g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
                ReleaseDC(hwnd, dc);
            }
            const int pt = -MulDiv(11, g_dpi, 72);
            g_font = CreateFontW(pt, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            g_fontBold = CreateFontW(pt, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                     OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            g_fontQ = CreateFontW(-MulDiv(13, g_dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                  DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            {   // 按真实 DPI 重设窗口大小，否则 125%/150% 缩放下布局会溢出被裁
                RECT rc = {0, 0, S(960), S(700)};
                AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
                SetWindowPos(hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                             SWP_NOMOVE | SWP_NOZORDER);
            }
            createControls(hwnd);
            app.exeDir = selfDir();
            app.langs = scanLangs(app.exeDir / L"题库");
            refreshLangCombo();
            reloadBank(hwnd);
            showPanel(hwnd);
            // 选中第一门语言直接开刷，别让人对着空窗口发呆
            if (!app.langs.empty()) startSet(hwnd, 0);
            if (!app.langs.empty()) SetFocus(g_lang);
            return 0;
        }
        case WM_SIZE:
            layout(hwnd);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = S(820);
            mmi->ptMinTrackSize.y = S(600);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == ID_LANG && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(g_lang, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && sel < static_cast<int>(app.langs.size())) {
                    app.langIdx = sel;
                    reloadBank(hwnd);
                    startSet(hwnd, 0);   // 选完语言立刻开始，不用再找按钮
                }
                return 0;
            }
            if (id == ID_SEQ)    { startSet(hwnd, 0); return 0; }
            if (id == ID_RAND)   { startSet(hwnd, 1); return 0; }
            if (id == ID_WRONG)  { startSet(hwnd, 2); return 0; }
            if (id == ID_STUDY)  { enterStudy(hwnd); return 0; }
            if (id == ID_BACK)   {
                app.studyView = false;
                showPanel(hwnd);
                reloadBank(hwnd);
                if (!app.bank.questions.empty()) startSet(hwnd, 0);
                return 0;
            }
            if (id == ID_SUBMIT) { submitAnswer(hwnd); return 0; }
            if (id == ID_NEXT)   { nextQuestion(hwnd); return 0; }
            if (id == ID_AI)     { askAI(hwnd); return 0; }
            if (id == ID_CHAPLIST && code == LBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(g_chapList, LB_GETCURSEL, 0, 0));
                showChapter(sel);
                return 0;
            }
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 自检：不开窗口，只把题库统计写到 selftest.txt，用于验证引擎在 GUI 程序里能跑
static int selfTest(const fs::path& dir) {
    std::vector<Lang> langs = scanLangs(dir / L"题库");
    std::ofstream out(dir / L"selftest.txt", std::ios::binary);
    out << "语言数：" << langs.size() << "\n";
    for (auto& l : langs) {
        Bank b = loadBank(l.bankDir);
        size_t ch = loadChapters(l.learnDir).size();
        out << "  " << l.name << "  题目 " << b.questions.size() << "  教程 " << ch
            << "  告警 " << b.warnings.size() << "\n";
        for (auto& w : b.warnings) out << "    ! " << w << "\n";
    }
    out << "ok\n";
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int show) {
    g_inst = inst;
    SetProcessDPIAware();
    SetConsoleOutputCP(CP_UTF8);

    const fs::path dir = selfDir();
    std::wstring cmd = cmdLine ? cmdLine : L"";
    if (cmd.find(L"--selftest") != std::wstring::npos) return selfTest(dir);

    // 让相对路径（错题本.txt / ai.json）落在 exe 同目录
    SetCurrentDirectoryW(dir.wstring().c_str());
    app.exeDir = dir;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"BeginnerPracticeWnd";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;

    if (!RegisterClassExW(&wc)) {
        MessageBoxW(nullptr, L"窗口类注册失败", L"错误", MB_ICONERROR);
        return 1;
    }

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"编程新手练习器",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                                MulDiv(960, 96, 96), 700, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, show ? show : SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            HWND focus = GetFocus();
            if (focus == g_ans) {
                submitAnswer(hwnd);
                continue;
            }
            if (app.answered && !app.studyView) {
                nextQuestion(hwnd);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
