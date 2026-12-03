/* The page's "Copy as cURL" reader, taken from web/index.html. Run with node. */
"use strict";
const fs = require("fs");
const html = fs.readFileSync(__dirname + "/../web/index.html", "utf8");
const from = html.indexOf("function shellWords("), to = html.indexOf("function addMsg(");
const t = (key) => key;
const { parseCurl, readLink } = new Function("t", html.slice(from, to) + "; return { parseCurl: parseCurl, readLink: readLink };")(t);

let checks = 0, failures = 0;
function check(ok, what) { checks++; if (!ok) { failures++; console.log("FAIL: " + what); } }
function error(text) { try { parseCurl(text); return ""; } catch (e) { return e.message; } }

function test_parseCurl_chrome_cmd_gives_link_and_headers() {
  /* arrange: Chrome on Windows, "Copy as cURL (cmd)" */
  const text = 'curl ^"https://files.example/f.zip?a=1^&b=^%^20x^" ^\r\n  -H ^"accept: */*^" ^\r\n' +
    '  -H ^"authorization: Bearer ab.c==^" ^\r\n  -b ^"sid=^\\^"q^\\^"; t=1^%^2F2^" ^\r\n  -H ^"referer: https://files.example/page?x=1^&y=2^" ^\r\n' +
    '  -H ^"user-agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)^"';
  /* act */
  const c = parseCurl(text);
  /* assert */
  check(c.url === "https://files.example/f.zip?a=1&b=%20x", "cmd: link " + c.url);
  check(c.cookie === 'sid="q"; t=1%2F2', "cmd: cookie " + c.cookie);
  check(c.auth === "Bearer ab.c==" && c.referer === "https://files.example/page?x=1&y=2", "cmd: login and referer");
  check(c.agent === "Mozilla/5.0 (Windows NT 10.0; Win64; x64)", "cmd: agent " + c.agent);
}

function test_parseCurl_chrome_bash_gives_link_and_headers() {
  /* arrange: "Copy as cURL (bash)" */
  const text = "curl 'https://files.example/f.zip?a=1&b=%20x' \\\n  -H 'accept: */*' \\\n  -H 'Cookie: sid=\"q\"; t=1' \\\n" +
    "  -H $'x-a: it\\'s\\u0021' \\\n  -A 'Agent/1' \\\n  -e 'https://files.example/' \\\n  --compressed --insecure";
  /* act */
  const c = parseCurl(text);
  /* assert */
  check(c.url === "https://files.example/f.zip?a=1&b=%20x" && c.cookie === 'sid="q"; t=1', "bash: link and cookie");
  check(c.agent === "Agent/1" && c.referer === "https://files.example/", "bash: agent and referer");
  check(parseCurl("curl -L -o out.bin -u 'me:pw' \"https://x.example/a\\\"b\"").auth === "Basic bWU6cHc=", "a user and password become a login");
  check(parseCurl("curl -H'Cookie: a=1' --url https://x.example/f").cookie === "a=1", "a header next to its option");
  check(parseCurl("curl -b cookies.txt https://x.example/f").cookie === "", "a cookie file is not a cookie");
}

function test_parseCurl_bad_commands_say_why() {
  /* act + assert */
  check(error("curl 'https://x.example/f' --data-raw 'a=1'") === "curl_post", "a form is refused");
  check(error("curl 'https://x.example/f' -X POST") === "curl_post", "POST is refused");
  check(error("curl 'https://x.example/f") === "curl_bad", "a cut command is refused");
  check(error("curl -H 'a: b'") === "curl_bad", "no link is refused");
  check(error("curl 'https://x.example/f' ;\ncurl 'https://x.example/g'") === "curl_bad", "several commands are refused");
  check(error("curl 'file:///etc/passwd'") === "curl_bad", "another kind of link is refused");
}

function test_readLink_takes_one_link() {
  /* act */
  const one = readLink("https://a.example/1");
  let error = "";
  try { readLink("https://a.example/1\nhttps://a.example/2"); } catch (e) { error = e.message; }
  /* assert */
  check(one.url === "https://a.example/1" && error === "one_link", "one link at a time");
  check(readLink("curl 'https://x.example/f' -H 'Cookie: a=1'").cookie === "a=1", "a cURL command still works");
}

test_parseCurl_chrome_cmd_gives_link_and_headers();
test_parseCurl_chrome_bash_gives_link_and_headers();
test_parseCurl_bad_commands_say_why();
test_readLink_takes_one_link();
console.log("test_curl: " + checks + " checks, " + failures + " failures");
process.exit(failures ? 1 : 0);
