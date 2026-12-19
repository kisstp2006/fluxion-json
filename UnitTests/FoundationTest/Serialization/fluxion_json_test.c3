// SPDX-License-Identifier: MIT OR Apache-2.0
// The C3 module against what the Zig library reads and writes. Run with
// `zig build test-c3 -Dc3c=<path to c3c>`.
module fluxion::foundation::json::tests;
import fluxion::foundation::json;
import std::core::test;
import libc;

fn void reads_tokens() @test
{
	String text = "{name: 'Ada', \"tags\": [0x1F, +1.5, true, null,], // trailing\n}";
	json::Reader r;
	r.init(text, syntax: json::SYNTAX_JSON5);
	defer r.free();
	char[12] kinds = { json::OBJECT_BEGIN, json::KEY, json::STRING, json::KEY, json::ARRAY_BEGIN, json::NUMBER, json::NUMBER, json::BOOL, json::NULL, json::ARRAY_END, json::OBJECT_END, json::END };
	foreach (kind : kinds)
	{
		assert((r.peek()!!) == kind, "peek");
		json::Token t = r.next()!!;
		assert(t.kind == kind, "kind");
		if (t.kind == json::KEY) test::@check(t.str() == "name" || t.str() == "tags", "key");
		if (t.kind == json::STRING) test::@check(t.str() == "Ada", "string");
	}
}

fn void reads_cbor() @test
{
	// {"a": [1, -2, 1.5, h'fbff']} after the self-described tag.
	char[*] bytes = x"d9d9f7 a1 6161 84 01 21 f93e00 42fbff";
	json::Reader r;
	r.init(&bytes);
	defer r.free();
	r.next()!!;
	test::@check(r.next()!!.str() == "a", "key");
	r.next()!!;
	test::@check(r.next()!!.str() == "1", "1");
	test::@check(r.next()!!.str() == "-2", "-2");
	test::@check(r.next()!!.str() == "1.5", "1.5");
	test::@check(r.next()!!.str() == "-_8", "base64url");
	assert(r.depth() == 2, "depth");
}

fn void says_what_is_wrong() @test
{
	json::Diagnostics d;
	d.set_file("settings.json");
	json::Reader r;
	r.init("[01]", diagnostics: &d);
	defer r.free();
	r.next()!!;
	test::@error(r.next(), json::SYNTAX_ERROR);
	test::@check(d.message() == "JSON numbers cannot have leading zeros: write 1", "message");
	char[json::MAX_DIAGNOSTICS_TEXT] out;
	test::@check(d.format(&out) == "settings.json:1:2: JSON numbers cannot have leading zeros: write 1\n    [01]\n     ^", "formatted");

	json::Reader deep;
	deep.init("[[[1]]]", max_depth: 2);
	defer deep.free();
	deep.next()!!;
	deep.next()!!;
	test::@error(deep.next(), json::TOO_DEEP);
	test::@check(json::valid("[1, 2]"), "valid");
	test::@check(!json::valid("[1, 2,]"), "trailing comma");
	test::@check(json::valid("[1, 2,]", syntax: json::SYNTAX_JSONC), "jsonc");
}

fn void writes_what_zig_writes() @test
{
	json::Writer w;
	w.init(indent: 2);
	defer w.free();
	w.begin_object()!!;
	w.key("name")!!;
	w.write_string("Ada")!!;
	w.key("pos")!!;
	w.begin_array()!!;
	w.write_f64(1.5)!!;
	w.write_f32(0.1)!!;
	w.write_i64(-7)!!;
	w.write_i128(int128::min)!!;
	w.end_array()!!;
	w.key("note")!!;
	w.begin_string()!!;
	w.write_string_part("caf\xC3")!!;
	w.write_string_part("\xA9")!!;
	w.end_string()!!;
	w.end_object()!!;
	test::@check((String)w.written() == "{\n  \"name\": \"Ada\",\n  \"pos\": [1.5, 0.1, -7, -170141183460469231731687303715884105728],\n  \"note\": \"caf\xC3\xA9\"\n}", "indented");

	json::Writer c;
	c.init(format: json::FORMAT_CBOR);
	defer c.free();
	c.begin_array()!!;
	c.write_u64(1000)!!;
	c.write_f64(1.1)!!;
	c.write_null()!!;
	c.end_array()!!;
	test::@check(c.written() == x"d9d9f7 9f 1903e8 fb3ff199999999999a f6 ff"[..], "cbor");

	char[] back = json::reformat(c.written())!!;
	defer libc::free(back.ptr);
	test::@check((String)back == "[1000,1.1,null]", "reformat");

	json::Writer f;
	f.init(non_finite: json::NON_FINITE_FAIL);
	defer f.free();
	test::@error(f.write_f64(double::inf), json::NON_FINITE_NUMBER);
}

fn void numbers_both_ways() @test
{
	char[json::MAX_FLOAT_LEN] buf;
	test::@check(json::format_f64(0.1 + 0.2, &buf) == "0.30000000000000004", "0.1 + 0.2");
	test::@check(json::format_f64(1e21, &buf) == "1e+21", "1e21");
	test::@check(json::format_f64(100.0, &buf) == "100.0", "100");
	test::@check(json::format_f32(0.1, &buf) == "0.1", "f32");
	assert(json::to_f64("0.1")!! == 0.1, "0.1");
	assert(json::to_f64("0x1F")!! == 31.0, "hex");
	assert(json::to_f32("1.5")!! == 1.5, "f32");
	assert(json::to_i64("3e2")!! == 300, "3e2");
	assert(json::to_u64("18446744073709551615")!! == ulong::max, "u64 max");
	test::@error(json::to_i64("3.5"), json::NOT_A_NUMBER);
	test::@error(json::to_f64("1e"), json::NOT_A_NUMBER);
	test::@check(json::is_integer("-0x10") && !json::is_integer("1e3"), "is_integer");
	test::@check(json::is_json("-1.5E-3") && !json::is_json("+1"), "is_json");
	assert(json::abi_version() == json::ABI_VERSION, "abi");
}
