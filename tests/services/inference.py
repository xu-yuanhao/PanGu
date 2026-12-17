"""Offline end-to-end tests of the installed model service contract."""
import http.server
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time

exe = sys.argv[1]
models = subprocess.check_output([exe, "-"], text=True).splitlines()
assert len(set(models)) == 154 and sum(m.startswith("classifier\t") for m in models) == 80
calls = []
waiting = threading.Event()
image = dict(type="image", mimeType="image/png", data="AQID")
url = "data:image/png;base64,AQID"
context = dict(state={"task": "sample"}, images=[image], questions={
    "ok": dict(type="bool", instructions="Accept?", criteria={"true":"good","false":"bad"}),
    "rate": dict(type="score", instructions="Rate", criteria=["low","high"]),
    "topic": dict(type="choice", instructions="Select", criteria=dict(a="Apple", b="")),
})


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        mode = self.path.split("/")[1]
        calls.append((self.path, self.headers, body))
        if mode in ("timeout", "cancel", "limit") or (mode == "retry" and len(calls)==1):
            self.send_response(504 if mode=="timeout" else 429)
            self.send_header("retry-after-ms", "5000" if mode in ("cancel", "limit") else "1")
            self.end_headers()
            waiting.set()
            return
        if mode=="malformed":
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'not JSON')
            return
        if mode=="deadline":
            time.sleep(.12)
            return
        answers = dict(ok=dict(type="noul",noul=.9),rate=dict(type="score",score=1,confidence=.8),
                       topic=dict(type="choice",choice="a",probabilities=dict(a=.8,b=.2),confidence=.8))
        if mode=="invalid":
            del answers["topic"]["confidence"]
        if self.path.endswith("/decisions"):
            answers = [dict(name="topic",type="choice",choice="a",confidence=.8,
                            probabilities=[dict(value="a",probability=.8),dict(value="b",probability=.2)]),
                       dict(name="rate",**answers["rate"]),
                       dict(name="ok",type="refusal" if mode=="refusal" else "predicate",probability=.9)]
        result = dict(answers=answers, usage=dict(input_tokens=300000,output_tokens=2))
        if self.path.endswith("/run"):
            if mode=="nested":
                result=dict(state="Completed",result=result)
            result=dict(success=mode!="failed",result=result)
        if self.path.endswith("/chat/completions"):
            result=dict(id="image-id",choices=[dict(message=dict(content="caption",
                images=[dict(image_url=url),dict(image_url=dict(url=url)),dict(image_url="https://invalid/")]))],
                usage=dict(prompt_tokens=8,completion_tokens=2,prompt_tokens_details=dict(cached_tokens=5,cache_write_tokens=2)))
        self.send_response(200)
        self.send_header("Content-Type","application/json")
        self.end_headers()
        self.wfile.write(json.dumps(result).encode())


with tempfile.TemporaryDirectory() as tmp, http.server.HTTPServer(("127.0.0.1",0),Peer) as server:
    thread=threading.Thread(target=server.serve_forever,daemon=True)
    thread.start()
    root=Path(tmp)
    cfg,ctx,opts=[root/name for name in ("models.json","context.json","options.json")]
    env={k:v for k,v in os.environ.items() if k.upper() in ("PATH","SYSTEMROOT","TEMP","TMP")}
    env.update(TYPESAFE_API_KEY="fixture", AI_GATEWAY_API_KEY="fixture", NO_PROXY="*", no_proxy="*")

    def run(mode,provider="typesafe",model="jev-latest",data=context,error=False,kind="classifier"):
        calls.clear()
        waiting.clear()
        base=f"http://127.0.0.1:{server.server_port}/{mode}/"
        entry=dict(baseUrl=base)
        if provider not in ("typesafe","vercel-ai-gateway"):
            entry["apiKey"]="fixture"
        if mode.startswith("custom"):
            entry.update(headers={"X-Test":"provider","X-Layer":"provider","X-Hidden":"hidden"},
                         models=[dict(type="classifier",id="same",api="typesafe-system-one",
                                      input=["text","image"],compat=dict(imageInput="state-image-urls"),
                                      headers={"x-layer":"model"}),
                                 dict(type="image",id="same",api="openrouter-images",
                                      output=["image"],headers={"X-Layer":"model"})],
                         modelOverrides={"same":dict(headers={"x-hidden":None})})
        cfg.write_text(json.dumps(dict(providers={provider:entry})))
        ctx.write_text(json.dumps(data))
        options=dict(headers={"x-test":"first","X-Test":"yes"},maxRetryDelayMs=20 if mode=="limit" else 6000)
        if mode.startswith("custom"):
            options.update(identity=dict(userAgent=dict(custom="PanGu-test"),attribution=dict(
                name="sample",url="https://example.org",categories=["cli-agent","test"])))
            listed=subprocess.check_output([exe,cfg],text=True).splitlines()
            assert len(listed)==156 and listed[-2:]==[f"{k}\t{provider}\tsame" for k in ("classifier","image")]
        if mode=="headers":
            options["headers"].update(Authorization=None,**{"typesafe-danger-zone-images":None})
        if mode=="deadline":
            options.update(timeoutMs=40,maxRetries=0)
        opts.write_text(json.dumps(options))
        args=[exe,cfg,kind,provider,model,ctx,opts]
        if mode=="cancel":
            proc=subprocess.Popen(args,env=env,stdout=subprocess.PIPE,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name=="nt" else 0)
            try:
                assert waiting.wait(3)
                proc.send_signal(signal.CTRL_BREAK_EVENT if os.name=="nt" else signal.SIGINT)
                raw=proc.communicate(timeout=2)[0]
                assert proc.returncode==130 and json.loads(raw)["stopReason"]=="aborted"
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
            return
        proc=subprocess.run(args,env=env,capture_output=True,timeout=8)
        assert proc.returncode==int(error),(mode,proc.returncode,proc.stdout,proc.stderr)
        result=json.loads(proc.stdout)
        assert result["stopReason"]==("error" if error else "stop")
        assert result["model"]==model and result["provider"]==provider
        for path,h,payload in calls:
            assert h.get_all("X-Test")==["yes"]
            if mode=="headers":
                assert not h.get("Authorization") and not h.get("TypeSafe-Danger-Zone-Images")
            else:
                assert h["Authorization"]=="Bearer fixture"
            assert payload["model"]==model
        if not error and kind=="classifier":
            assert result["answers"]["ok"]==dict(type="bool",probability=.9)
            assert result["answers"]["topic"]["probabilities"]==dict(a=.8,b=.2)
            assert result["answers"]["rate"]["score"]==1
        return result

    # Typed overrides replace one builtin, and duplicate or mismatched declarations
    # fail installation without publishing a partial catalog.
    replacement=dict(type="classifier",id="jev-latest",input=["text"])
    for definitions,valid in [([replacement],True),([replacement,replacement],False),
                              ([dict(replacement,api="openrouter-images")],False),
                              ([dict(replacement,type="invalid")],False)]:
        cfg.write_text(json.dumps(dict(providers={"typesafe":dict(models=definitions)})))
        check=subprocess.run([exe,cfg],capture_output=True,timeout=5)
        assert (check.returncode==0)==valid
        if valid:
            assert len(check.stdout.splitlines())==154
    run("custom","openrouter","same")
    _,h,b=calls[0]
    assert h["User-Agent"]=="PanGu-test" and h.get_all("X-Layer")==["model"] and not h.get("X-Hidden")
    assert h["X-OpenRouter-Title"]=="sample" and h["HTTP-Referer"]=="https://example.org"
    assert h["X-OpenRouter-Categories"]=="cli-agent,test" and b["state"][0]["type"]=="image_url"
    run("custom-image","local","same",dict(input=[dict(type="text",text="sample")]),kind="image")
    assert calls[0][2]["modalities"]==["image"] and not calls[0][1].get("HTTP-Referer")
    run("custom-oc","opencode","same")
    assert calls[0][1]["x-opencode-client"]=="sample"
    run("custom-nv","nvidia","same")
    assert calls[0][1]["X-BILLING-INVOKE-ORIGIN"]=="Sample"
    assert run("malformed",error=True)["errorMessage"]=="Invalid provider JSON response" and len(calls)==1
    run("headers")
    run("retry")
    assert len(calls)==2
    path,headers,body=calls[-1]
    assert path=="/retry/systemone" and headers["TypeSafe-Danger-Zone-Images"]=="true"
    assert body["state"]==["<image-1>",context["state"]] and body["questions"]["ok"]["type"]=="noul"
    assert body["assets"]["<image-1>"]==dict(type="image",format="png",data_base64="AQID")
    run("gateway","vercel-ai-gateway","baseten/elephant-1",dict(context,images=[]))
    assert calls[0][0]=="/gateway/systemone" and "assets" not in calls[0][2]
    run("router","openrouter","~liquid/d1-latest")
    assert calls[0][2]["state"]==[dict(type="image_url",image_url=dict(url=url)),context["state"]]
    cf="cloudflare-workers-ai"
    run("nested",cf,"typesafe/jev")
    assert "assets" in calls[0][2]["input"] and not calls[0][1].get("TypeSafe-Danger-Zone-Images")
    run("direct",cf,"@cf/cloudflare/clef")
    assert calls[0][0]=="/direct/run" and calls[0][2]["input"]["images"]==[url]
    run("failed",cf,"@cf/cloudflare/clef",error=True)
    run("many",cf,"@cf/cloudflare/clef",dict(context,images=[image]*5),True)
    assert not calls
    run("text","opencode","jev-1.13",dict(context,images=[]))
    run("noimage","opencode","jev-1.13",error=True)
    assert not calls
    dec=("openai","gpt-6-luna")
    result=run("decision",*dec)
    assert result["usage"]["cost"]["total"]==.06
    body=calls[0][2]
    assert body["input"][0]["content"][1]["image_url"]==url
    assert body["questions"][0]["instructions"]=="Accept?\n\nTrue means: good\nFalse means: bad"
    assert body["questions"][1]["levels"]==[dict(label="low"),dict(label="high")]
    assert body["questions"][2]["choices"]==[dict(value="a",description="Apple"),dict(value="b")]
    run("plain",*dec,dict(context,images=[]))
    assert json.loads(calls[0][2]["input"])==context["state"]
    for result in (run("refusal",*dec,error=True),run("invalid",error=True)):
        assert not result["answers"] and result["usage"]["totalTokens"]==300002
    run("timeout",*dec,error=True)
    assert len(calls)==1
    assert "HTTP 429" in run("limit",error=True)["errorMessage"]
    assert len(calls)==1
    if os.name!="nt":
        run("cancel")
    result=run("images","openrouter","openrouter/auto",dict(input=[dict(type="text",text="sample"),image]),kind="image")
    assert result["output"]==[dict(type="text",text="caption"),image,image]
    assert result["responseId"]=="image-id" and result["usage"]["input"]==3 and result["usage"]["cacheRead"]==3
    body=calls[0][2]
    assert body["modalities"]==["image","text"] and body["stream"] is False
    assert body["messages"][0]["content"][1]["image_url"]["url"]==url
    assert run("deadline",error=True)["errorMessage"]=="Request timed out after 40ms"
    server.shutdown()
    thread.join()
