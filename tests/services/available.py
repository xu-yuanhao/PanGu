"""Pi models-runtime.test.ts: availability checks do not resolve OAuth."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    auth = Path(tmp, "auth.json")
    env = {k: v for k, v in os.environ.items() if k.upper() in ("PATH", "SYSTEMROOT", "TEMP", "TMP")}
    env.update(HOME=tmp, USERPROFILE=tmp, APPDATA=tmp)
    secret = "private-fixture-available"

    def query(*providers, error=False, **settings):
        before = auth.read_bytes() if auth.exists() else None
        p = subprocess.run([sys.argv[1], tmp, *providers], env=dict(env, **settings),
                           capture_output=True, timeout=6)
        assert p.returncode == int(error), (providers, p.returncode)
        assert secret.encode() not in p.stdout + p.stderr
        assert (auth.read_bytes() if auth.exists() else None) == before
        assert not Path(tmp, "auth.json.lock").exists()
        return [tuple(line.split("\t")) for line in p.stdout.decode().splitlines()]

    assert not query()
    assert not query("unknown-provider", GEMINI_API_KEY=secret)
    assert not query("cloudflare-ai-gateway", CLOUDFLARE_API_KEY=secret, CLOUDFLARE_ACCOUNT_ID="account")
    assert query("cloudflare-ai-gateway", CLOUDFLARE_API_KEY=secret,
                 CLOUDFLARE_ACCOUNT_ID="account", CLOUDFLARE_GATEWAY_ID="gateway")
    adc = Path(tmp, "fixture-adc.json")
    adc.write_text("intentionally not an access token")
    assert not query("google-vertex", GOOGLE_APPLICATION_CREDENTIALS=str(adc))
    vertex = query("google-vertex", GOOGLE_APPLICATION_CREDENTIALS=str(adc),
                   GOOGLE_CLOUD_PROJECT="project", GOOGLE_CLOUD_LOCATION="us-central1")
    assert vertex and all(row[3] == "ambient" for row in vertex)

    oauth = dict(type="oauth", access=secret, refresh=secret, expires=1)
    stored = {"openai": oauth, "github-copilot": dict(oauth, availableModelIds=["gpt-5.3-codex"]),
              "google": dict(type="api_key", key="$FIXTURE"), "deepseek": oauth}
    auth.write_text(json.dumps(stored))
    rows = query(FIXTURE=secret, OPENROUTER_API_KEY=secret, DEEPSEEK_API_KEY=secret)
    assert {p for _, p, _, _ in rows} == {"openai", "github-copilot", "google", "openrouter"}
    assert [r for r in rows if r[1] == "github-copilot"] == [("chat", "github-copilot", "gpt-5.3-codex", "oauth")]
    assert {kind for kind,p,_,_ in rows if p == "openrouter"} == {"chat", "classifier", "image"}
    assert all(source == {"openai":"oauth", "google":"stored", "github-copilot":"oauth",
                          "openrouter":"environment"}[p] for _,p,_,source in rows)
    assert not any(k == "classifier" and p == "openai" for k,p,_,_ in rows)
    assert query("openai") == [r for r in rows if r[1] == "openai"]
    stored["openai"] = dict(type="api_key", key=secret)
    auth.write_text(json.dumps(stored))
    assert ("classifier", "openai", "gpt-6-luna", "stored") in query("openai")
    auth.write_text(json.dumps({"amazon-bedrock":dict(type="api_key")}))
    signing = query("amazon-bedrock", AWS_ACCESS_KEY_ID="sample", AWS_SECRET_ACCESS_KEY=secret)
    assert signing and all(row[3] == "ambient" for row in signing)
    auth.write_text("{")
    assert not query("openai", error=True)
