// SPDX-License-Identifier: GPL-3.0-or-later
// The sandboxed Lua state (annokit/script/sandbox.hpp).

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../test_framework.hpp"

#include "annokit/core/random.hpp"
#include "annokit/script/sandbox.hpp"

using namespace annokit;

namespace {

/// Runs `source` and returns the result of its global function `result`.
script::Value evaluate(script::Sandbox& sandbox, const std::string& source) {
    const auto ran = sandbox.run("test", source);
    if (!ran) {
        std::fprintf(stderr, "%s\n", ran.error().message.c_str());
    }
    REQUIRE(ran.ok());
    auto value = sandbox.call("result");
    if (!value) {
        std::fprintf(stderr, "%s\n", value.error().message.c_str());
    }
    REQUIRE(value.ok());
    return std::move(value).value();
}

std::string text(script::Sandbox& sandbox, const std::string& source) {
    const script::Value value = evaluate(sandbox, source);
    const auto* string = std::get_if<std::string>(&value);
    REQUIRE(string != nullptr);
    return *string;
}

std::string error_of(script::Sandbox& sandbox, const std::string& source) {
    const auto ran = sandbox.run("test", source);
    REQUIRE(!ran.ok());
    return ran.error().message;
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

std::vector<script::Value> args(std::int64_t a, std::string b) {
    return {script::Value{a}, script::Value{std::move(b)}};
}

}  // namespace

TEST_CASE("script: runs a script and calls its functions with values") {
    script::Sandbox sandbox;
    REQUIRE(sandbox.run("greeting", "function greet(n, name) return name .. ' x' .. n end").ok());
    CHECK(sandbox.has_function("greet"));
    CHECK(!sandbox.has_function("missing"));

    const auto values = args(3, "Ahoy");
    const auto result = sandbox.call("greet", values);
    REQUIRE(result.ok());
    CHECK(std::get<std::string>(*result) == "Ahoy x3");

    CHECK(std::get<std::int64_t>(evaluate(sandbox, "function result() return 7 // 2 end")) == 3);
    CHECK(std::get<double>(evaluate(sandbox, "function result() return 7 / 2 end")) == 3.5);
    CHECK(std::get<bool>(evaluate(sandbox, "function result() return 1 < 2 end")));
    CHECK(std::holds_alternative<std::monostate>(evaluate(sandbox, "function result() end")));

    // Globals stay between runs and calls.
    REQUIRE(sandbox.run("a", "counter = 40").ok());
    REQUIRE(sandbox.run("b", "function bump() counter = counter + 1 return counter end").ok());
    REQUIRE(sandbox.call("bump").ok());
    CHECK(std::get<std::int64_t>(*sandbox.call("bump")) == 42);
}

TEST_CASE("script: errors name the script and line and leave the state usable") {
    script::Sandbox sandbox;
    const std::string syntax = error_of(sandbox, "x = = 1");
    CHECK(contains(syntax, "test:1:"));

    REQUIRE(sandbox.run("quests", "function fail()\n  error('no ships')\nend").ok());
    const auto failed = sandbox.call("fail");
    REQUIRE(!failed.ok());
    CHECK(failed.error().code == core::ErrorCode::ScriptError);
    CHECK(contains(failed.error().message, "quests:2: no ships"));

    const auto missing = sandbox.call("nothing");
    REQUIRE(!missing.ok());
    CHECK(missing.error().code == core::ErrorCode::NotFound);

    REQUIRE(sandbox.run("t", "function table_back() return {} end").ok());
    const auto table = sandbox.call("table_back");
    REQUIRE(!table.ok());
    CHECK(contains(table.error().message, "returned a table"));

    CHECK(contains(error_of(sandbox, "error({})"), "no text but a table"));
    CHECK(std::get<std::int64_t>(evaluate(sandbox, "function result() return 5 end")) == 5);
}

TEST_CASE("script: a text is read without running it, a syntax error with its line") {
    script::Sandbox sandbox;
    CHECK(sandbox.compile("scenario", "x = 1\nerror('not run')\n").ok());
    CHECK(!sandbox.has_function("later"));
    REQUIRE(sandbox.compile("scenario", "function later() end").ok());
    CHECK(!sandbox.has_function("later"));  // read, not run
    const auto bad = sandbox.compile("scenario", "x = 1\nif then\n");
    REQUIRE(!bad.ok());
    CHECK(contains(bad.error().message, "scenario:2:"));
}

TEST_CASE("script: no files, no clock, no loading of code") {
    script::Sandbox sandbox;
    CHECK(text(sandbox,
               "function result() return type(io) .. type(os) .. type(require) .. type(package) .. type(debug) end") ==
          "nilnilnilnilnil");
    CHECK(text(sandbox,
               "function result() return type(dofile) .. type(loadfile) .. type(load) .. type(collectgarbage) .. "
               "type(string.dump) .. type(math.randomseed) end") == "nilnilnilnilnilnil");
    CHECK(
        text(sandbox, "function result() return type(string.format) .. type(coroutine.wrap) .. type(utf8.char) end") ==
        "functionfunctionfunction");

    // Binary chunks are refused.
    const std::string binary("\x1bLua\x54", 5);
    CHECK(contains(error_of(sandbox, binary), "binary"));
}

TEST_CASE("script: no addresses in texts") {
    script::Sandbox sandbox;
    CHECK(text(sandbox, "function result() return tostring({}) .. ' ' .. tostring(print) end") == "table function");
    CHECK(text(sandbox, "function result() return string.format('%s|%5s', {}, true) end") == "table| true");
    CHECK(text(sandbox,
               "local t = setmetatable({}, {__tostring = function() return 'fleet' end})\n"
               "function result() return tostring(t) .. string.format(' %s', t) end") == "fleet fleet");
    CHECK(contains(error_of(sandbox, "local s = string.format('%p', {})"), "'%p' is not available"));
    CHECK(contains(error_of(sandbox, "local s = ('%-8p'):format({})"), "'%p' is not available"));
    CHECK(text(sandbox, "function result() return string.format('100%% %d', 5) end") == "100% 5");

    std::vector<std::string> lines;
    sandbox.set_print([&lines](std::string_view line) { lines.emplace_back(line); });
    REQUIRE(sandbox.run("p", "print('ships', 3, {}, nil)").ok());
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "ships\t3\ttable\tnil");
}

TEST_CASE("script: no finalizers and weak tables") {
    script::Sandbox sandbox;
    CHECK(contains(error_of(sandbox, "setmetatable({}, {__gc = function() end})"), "'__gc' is not available"));
    CHECK(contains(error_of(sandbox, "setmetatable({}, {__mode = 'k'})"), "'__mode' is not available"));
    CHECK(text(sandbox,
               "local t = setmetatable({}, {__index = function() return 'ok' end})\n"
               "function result() return t.anything end") == "ok");
}

TEST_CASE("script: random numbers come from the game") {
    script::Sandbox sandbox;
    REQUIRE(sandbox
                .run("dice",
                     "function roll() return math.random(6) end\n"
                     "function pick() return math.random(-3, 3) end\n"
                     "function any() return math.random() end\n"
                     "function wide() return math.random(0) end")
                .ok());
    const auto without = sandbox.call("roll");
    REQUIRE(!without.ok());
    CHECK(contains(without.error().message, "no random numbers"));

    core::Random generator(1234, 7);
    sandbox.set_random([&generator] { return generator.next(); });
    for (int i = 0; i < 200; ++i) {
        const auto roll = std::get<std::int64_t>(*sandbox.call("roll"));
        CHECK(roll >= 1 && roll <= 6);
        const auto pick = std::get<std::int64_t>(*sandbox.call("pick"));
        CHECK(pick >= -3 && pick <= 3);
        const double any = std::get<double>(*sandbox.call("any"));
        CHECK(any >= 0.0 && any < 1.0);
    }
    REQUIRE(sandbox.call("wide").ok());

    // The same generator gives the same rolls.
    std::vector<std::int64_t> first;
    std::vector<std::int64_t> second;
    for (auto* rolls : {&first, &second}) {
        generator = core::Random(99, 1);
        for (int i = 0; i < 20; ++i) {
            rolls->push_back(std::get<std::int64_t>(*sandbox.call("roll")));
        }
    }
    CHECK(first == second);

    CHECK(contains(error_of(sandbox, "local x = math.random(5, 1)"), "interval is empty"));
}

TEST_CASE("script: the instruction limit stops endless loops, also inside pcall") {
    script::Limits limits;
    limits.instructions = 100'000;
    script::Sandbox sandbox(limits);
    CHECK(contains(error_of(sandbox, "while true do end"), "ran too long"));
    CHECK(contains(error_of(sandbox, "while true do pcall(function() while true do end end) end"), "ran too long"));
    CHECK(contains(error_of(sandbox, "local co = coroutine.wrap(function() while true do end end) co()"),
                   "ran too long"));

    // Each entry starts with a fresh budget.
    REQUIRE(sandbox.run("loop", "function work(n) local s = 0 for i = 1, n do s = s + i end return s end").ok());
    const std::vector<script::Value> small{script::Value{std::int64_t{1000}}};
    CHECK(std::get<std::int64_t>(*sandbox.call("work", small)) == 500500);
    CHECK(sandbox.instructions_used() <= 10 * script::Sandbox::kInstructionStep);
    CHECK(std::get<std::int64_t>(*sandbox.call("work", small)) == 500500);
}

TEST_CASE("script: the memory limit stops a script that grows without end") {
    script::Limits limits;
    limits.memory_bytes = std::size_t{2} * 1024 * 1024;
    script::Sandbox sandbox(limits);
    const std::size_t empty = sandbox.memory_used();
    CHECK(empty > 0);
    CHECK(empty < limits.memory_bytes);

    CHECK(contains(error_of(sandbox, "local s = string.rep('x', 10 * 1024 * 1024)"), "bytes of memory"));
    CHECK(contains(error_of(sandbox, "local t = {} for i = 1, 1e9 do t[i] = i end"), "bytes of memory"));
    CHECK(sandbox.memory_used() <= limits.memory_bytes);

    // Still usable afterwards.
    CHECK(std::get<std::int64_t>(evaluate(sandbox, "function result() return 1 end")) == 1);
}

TEST_CASE("script: the order of pairs over string keys is the same in every state") {
    const std::string source =
        "local t = {}\n"
        "for _, name in ipairs({'wood', 'tools', 'bricks', 'cloth', 'wine', 'spices', 'tobacco', 'gold'}) do\n"
        "  t[name] = #name\n"
        "end\n"
        "function result() local s = '' for k in pairs(t) do s = s .. k .. ',' end return s end";
    script::Sandbox first;
    script::Sandbox second;
    const std::string order = text(first, source);
    CHECK(order == text(second, source));
    CHECK(order.size() == std::string("wood,tools,bricks,cloth,wine,spices,tobacco,gold,").size());
}

TEST_CASE("script: pairs and next go through a table in one order, however it was filled") {
    const std::string order =
        "local function order(t) local s = '' for k, v in pairs(t) do s = s .. tostring(k) .. '=' .. tostring(v) .. ' "
        "' "
        "end return s end\n";
    script::Sandbox sandbox;
    const std::string expected = "false=1 true=2 -3=3 0.5=4 1=5 2=6 2.5=7 10=8 1e+300=9 B=10 a=11 aa=12 ";
    CHECK(text(sandbox, order + "local t = {[10]=8, aa=12, [2.5]=7, [true]=2, a=11, [1]=5, [-3]=3, [false]=1, "
                                "[1e300]=9, [2]=6, B=10, [0.5]=4}\n"
                                "function result() return order(t) end") == expected);
    CHECK(text(sandbox, order +
                            "local t = {5, 6}\n for i = 100, 200 do t[i] = i end for i = 100, 200 do t[i] = nil end\n"
                            "t.aa=12 t.a=11 t.B=10 t[1e300]=9 t[10]=8 t[2.5]=7 t[0.5]=4 t[-3]=3 t[true]=2 t[false]=1\n"
                            "function result() return order(t) end") == expected);
    // next() alike, and nil at the end.
    CHECK(text(sandbox,
               "local t = {b=2, a=1, [1]=0}\n"
               "function result() local s, k, v = '', next(t) while k ~= nil do s = s .. k .. v k, v = next(t, k) "
               "end return s .. tostring(next({})) end") == "10a1b2nil");
    // Entries may be changed and removed on the way.
    CHECK(text(sandbox,
               "local t = {a=1, b=2, c=3, d=4}\n"
               "function result() local s = '' for k, v in pairs(t) do s = s .. k .. v t[k] = nil t.c = nil "
               "if t.d then t.d = 9 end end return s .. tostring(next(t)) end") == "a1b2d9nil");
    // An object of the script's own way to be gone through.
    CHECK(text(sandbox,
               "local t = setmetatable({}, {__pairs = function() return function(_, k) if not k then return 'x' "
               "end end, nil, nil end})\n"
               "function result() local s = '' for k in pairs(t) do s = s .. k end return s end") == "x");
    // A table as a key has only its address to be sorted by.
    const auto failed = sandbox.run("mod", "for k in pairs({[{}] = 1}) do end");
    REQUIRE(!failed.ok());
    CHECK(failed.error().message.find("a table as a key") != std::string::npos);
    CHECK(!sandbox.run("mod", "next({a = 1}, 'b')").ok());
}

TEST_CASE("script: mathematics give the same digits on every system") {
    script::Sandbox sandbox;
    const auto digits = [&](const std::string& expression) {
        return text(sandbox, "function result() return string.format('%.17g', " + expression + ") end");
    };
    CHECK(digits("math.sin(1)") == "0.8414709848078965");
    CHECK(digits("math.cos(1)") == "0.54030230586813977");
    CHECK(digits("math.exp(1)") == "2.7182818284590455");
    CHECK(digits("math.log(2)") == "0.69314718055994529");
    CHECK(digits("math.log(8, 2)") == "3");
    CHECK(digits("math.log(1e15, 10)") == "15");
    CHECK(digits("math.atan(1, -1)") == "2.3561944901923448");
    CHECK(digits("math.acos(-1)") == "3.1415926535897931");
    CHECK(digits("2^10") == "1024");
    CHECK(digits("2^0.5") == "1.4142135623730951");
    CHECK(digits("(-2.0)^3") == "-8");
    CHECK(digits("10^-2") == "0.01");
    // Many results in one number: another processor or C library that rounds one of them otherwise
    // changes it.
    CHECK(text(sandbox,
               "local h = 0\n"
               "local function add(x) h = (h * 31 + string.unpack('<i8', string.pack('<d', x))) end\n"
               "for i = 1, 5000 do local x = i * 0.37\n"
               "  add(math.sin(x)) add(math.cos(x)) add(math.tan(x)) add(math.atan(x, 3 - x)) add(math.exp(x / 10))\n"
               "  add(math.log(x)) add(math.log(x, 2)) add(math.log(x, 10)) add(x ^ 1.7) add(1 / x ^ 0.3)\n"
               "  add(math.asin(i / 5000)) add(math.acos(i / 5000)) end\n"
               "function result() return string.format('%016x', h) end") == "03cb9c46388e3fb2");
}

TEST_CASE("script: the game can share out one allowance of instructions over several calls") {
    script::Sandbox sandbox;
    REQUIRE(sandbox.run("mod", "function work() for i = 1, 20000 do end end").ok());
    CHECK(sandbox.call("work").ok());
    CHECK(sandbox.instructions_used() >= 20000);
    sandbox.limit_instructions(5000);
    CHECK(!sandbox.call("work").ok());
    sandbox.limit_instructions(1'000'000);
    CHECK(sandbox.call("work").ok());
}

TEST_CASE("script: work inside a single library function counts towards the instruction limit") {
    script::Limits limits;
    limits.instructions = 1'000'000;
    script::Sandbox sandbox(limits);
    REQUIRE(sandbox
                .run("setup",
                     "text = ('a'):rep(100000)\n"
                     "other = ('a'):rep(99999) .. 'a'\n"
                     "list = {} for i = 1, 1000 do list[i] = 'x' end\n"
                     "endless = setmetatable({}, {__len = function() return math.maxinteger - 1 end})")
                .ok());
    for (const char* script : {
             "string.find(text, ('a-'):rep(20) .. 'b')",      // patterns that try everything
             "string.match(text, '.-.-.-.-b')",               //
             "string.gsub(text, '%bab', '')",                 //
             "string.find(text, '(a*)%1b')",                  //
             "for m in string.gmatch(text, 'a*a*b') do end",  //
             "for i = 1, 1e6 do string.find(text, text .. 'b', 1, true) end",
             "for i = 1, 1e6 do local s = text .. i end",                // long strings
             "for i = 1, 1e6 do local s = text:upper() end",             //
             "for i = 1, 1e6 do local s = text == other end",            //
             "for i = 1, 1e6 do local s = text < other end",             //
             "for i = 1, 1e6 do local s = utf8.len(text) end",           //
             "table.move({}, 1, math.maxinteger - 1, 2)",                // lists
             "table.insert(endless, 1, 1)",                              //
             "table.remove(endless, 1)",                                 //
             "for i = 1, 1e6 do table.concat(list) end",                 //
             "for i = 1, 1e6 do table.sort(list) end",                   //
             "while true do pcall(string.find, text, '.-.-.-.-b') end",  // caught, and still over
         }) {
        const std::string error = error_of(sandbox, script);
        CHECK(contains(error, "ran too long"));
    }
    // What a script does every day costs little and gives what it did.
    CHECK(text(sandbox, "function result() return ('k = v; x = y'):gsub('(%w+) = (%w+)', '%2 = %1') end") ==
          "v = k; y = x");
    CHECK(text(sandbox, "function result() return ('f(a(b)c)d'):match('%b()') end") == "(a(b)c)");
    CHECK(text(sandbox,
               "function result() local t = {1, 2, 3} table.insert(t, 1, 0) table.remove(t, 2)\n"
               "return table.concat(t, ',') .. table.concat(t, '-', 2, 3) end") == "0,2,32-3");
    CHECK(sandbox.instructions_used() <= 2 * script::Sandbox::kInstructionStep);
    CHECK(contains(error_of(sandbox, "('x'):find(nil)"), "to 'find'"));  // errors still name the function
}

TEST_CASE("script: a table that holds others many times over is refused by the game's functions") {
    script::Sandbox sandbox;
    REQUIRE(sandbox
                .add_function(
                    "game", "take",
                    [](std::span<const script::Value>) -> core::Result<script::Value> { return script::Value{true}; })
                .ok());
    CHECK(sandbox.run("few", "game.take({name = 'a', 1, 2, {3}})").ok());
    CHECK(contains(error_of(sandbox,
                            "local t = {1} for d = 1, 6 do local u = {} for i = 1, 4000 do u[i] = t end t = u end "
                            "game.take(t)"),
                   "too much was given"));
    CHECK(contains(error_of(sandbox, "local s, t = ('a'):rep(1e6), {} for i = 1, 1000 do t[i] = s end game.take(t)"),
                   "too much was given"));
    CHECK(contains(error_of(sandbox, "local t = {} for i = 1, 1000 do t[i] = {[4096] = 1} end game.take(t)"),
                   "too much was given"));
}
