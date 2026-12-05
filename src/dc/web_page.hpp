// ps5-discord - The sign-in page the console serves to a PC on the same network.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

namespace dc::web
{

inline constexpr const char *kSignInPage = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PSCord - Sign In</title>
<style>
  * { box-sizing: border-box; }
  body { margin: 0; min-height: 100vh; display: grid; place-items: center; background: #5865f2;
         font-family: "gg sans", "Segoe UI", Roboto, "Helvetica Neue", Arial, sans-serif; color: #f2f3f5; }
  .card { width: min(480px, calc(100vw - 32px)); background: #313338; border-radius: 8px; padding: 32px;
          box-shadow: 0 8px 24px rgba(0,0,0,.35); }
  h1 { margin: 0 0 8px; font-size: 24px; text-align: center; }
  .sub { margin: 0 0 24px; color: #b5bac1; text-align: center; font-size: 15px; }
  label { display: block; margin: 16px 0 8px; font-size: 12px; font-weight: 700; letter-spacing: .02em;
          text-transform: uppercase; color: #b5bac1; }
  input { width: 100%; padding: 10px; border: 0; border-radius: 4px; background: #1e1f22; color: #f2f3f5;
          font-size: 16px; outline: none; }
  input:focus { box-shadow: 0 0 0 2px #5865f2; }
  button { width: 100%; margin-top: 24px; padding: 12px; border: 0; border-radius: 4px; background: #5865f2;
           color: #fff; font-size: 16px; font-weight: 600; cursor: pointer; }
  button:hover { background: #4752c4; }
  button:disabled { opacity: .6; cursor: progress; }
  .msg { margin-top: 16px; min-height: 20px; font-size: 14px; color: #fa777c; }
  .msg.ok { color: #23a55a; }
  .captcha { display: flex; justify-content: center; margin-top: 20px; }
  .hidden { display: none; }
  details { margin-top: 28px; color: #b5bac1; font-size: 14px; }
  summary { cursor: pointer; }
  .done { text-align: center; font-size: 18px; }
  .note { margin-top: 24px; font-size: 12px; color: #949ba4; text-align: center; }
</style>
</head>
<body>
<div class="card">
  <h1>PSCord</h1>
  <p class="sub">Sign in to your account. The details go straight to the PS5, and PSCord connects to Discord itself.</p>

  <form id="login">
    <label for="email">Email or phone number</label>
    <input id="email" autocomplete="username" required>
    <label for="password">Password</label>
    <input id="password" type="password" autocomplete="current-password" required>
    <div id="captcha" class="captcha hidden"></div>
    <button id="send" type="submit">Sign In</button>
  </form>

  <form id="mfa" class="hidden">
    <label for="code">Two-factor authentication code</label>
    <input id="code" inputmode="numeric" autocomplete="one-time-code" placeholder="6-digit code or backup code" required>
    <button type="submit">Confirm</button>
  </form>

  <div id="done" class="done hidden"></div>
  <div id="msg" class="msg"></div>

  <details id="tokenbox">
    <summary>Sign in with a token</summary>
    <form id="token">
      <label for="tokenvalue">Discord token</label>
      <input id="tokenvalue" type="password">
      <button type="submit">Sign in with a token</button>
    </form>
  </details>
  <p class="note">Your password is not stored on this computer. The PS5 keeps only the session Discord gives it.</p>
</div>

<script src="https://js.hcaptcha.com/1/api.js?render=explicit" async defer></script>
<script>
const $ = (id) => document.getElementById(id);
let ticket = "";

function show(text, ok) {
  $("msg").textContent = text || "";
  $("msg").className = ok ? "msg ok" : "msg";
}

function discordError(r) {
  const e = r.errors || {};
  for (const field of ["login", "password", "code", "token"]) {
    const list = e[field] && e[field]._errors;
    if (list && list.length) return list[0].message;
  }
  return r.message || "Sign-in failed";
}

async function post(path, body) {
  const res = await fetch(path, { method: "POST", headers: { "Content-Type": "application/json" },
                                  body: JSON.stringify(body) });
  return res.json();
}

function finished() {
  ["login", "mfa", "tokenbox"].forEach((id) => $(id).classList.add("hidden"));
  $("done").classList.remove("hidden");
  $("done").textContent = "Signed in. You can look at the PS5 screen.";
  show("");
}

async function handle(r) {
  if (r.ok) return finished();
  if (r.mfa && r.ticket) {
    ticket = r.ticket;
    $("login").classList.add("hidden");
    $("mfa").classList.remove("hidden");
    $("code").focus();
    return show("");
  }
  if (r.captcha_sitekey) {
    if (typeof hcaptcha === "undefined") return show("Could not load the verification, reload the page.");
    const box = $("captcha");
    box.innerHTML = "";
    box.classList.remove("hidden");
    const id = hcaptcha.render(box, {
      sitekey: r.captcha_sitekey,
      theme: "dark",
      callback: async (key) => {
        show("Signing in...", true);
        box.classList.add("hidden");
        await handle(await post("/api/login", { login: $("email").value, password: $("password").value,
          captcha_key: key, captcha_rqtoken: r.captcha_rqtoken || "", captcha_session_id: r.captcha_session_id || "" }));
      },
    });
    if (r.captcha_rqdata) hcaptcha.setData(id, { rqdata: r.captcha_rqdata });
    return show("Discord is asking for verification: tick the box.", true);
  }
  show(discordError(r));
}

$("login").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  $("send").disabled = true;
  show("Signing in...", true);
  try {
    await handle(await post("/api/login", { login: $("email").value, password: $("password").value }));
  } catch (e) {
    show("Could not reach the PS5. Is the app open?");
  }
  $("send").disabled = false;
});

$("mfa").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  show("Checking...", true);
  try {
    await handle(await post("/api/mfa", { code: $("code").value.replace(/\s/g, ""), ticket }));
  } catch (e) {
    show("Could not reach the PS5. Is the app open?");
  }
});

$("token").addEventListener("submit", async (ev) => {
  ev.preventDefault();
  const r = await post("/api/token", { token: $("tokenvalue").value.trim() });
  if (r.ok) {
    $("done").classList.remove("hidden");
    $("done").textContent = "Token sent to the PS5. You can look at the PS5 screen.";
    ["login", "mfa", "tokenbox"].forEach((id) => $(id).classList.add("hidden"));
    show("");
  } else {
    show(discordError(r));
  }
});

setInterval(async () => {
  try {
    const s = await (await fetch("/api/state")).json();
    if (s.state === "ready") {
      ["login", "mfa", "tokenbox"].forEach((id) => $(id).classList.add("hidden"));
      $("done").classList.remove("hidden");
      $("done").textContent = (s.me ? s.me + " as" : "") + " signed in on the PS5.";
      show("");
    }
  } catch (e) {}
}, 3000);
</script>
</body>
</html>
)HTML";

} // namespace dc::web
