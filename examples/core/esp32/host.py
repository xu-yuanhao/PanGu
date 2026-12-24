"""Serial peer for examples/core/esp32. Credentials stay on the host."""
import argparse
import json
import os
import time
import serial

def chat(messages):
    import requests
    response = requests.post(
        os.getenv("PANGU_DEEPSEEK_ENDPOINT") or "https://api.deepseek.com/chat/completions",
        headers={"Authorization": "Bearer " + os.environ["DEEPSEEK_API_KEY"]},
        json={"model": os.getenv("PANGU_MODEL") or "deepseek-chat",
              "messages": messages, "stream": False,
              "tools": [{"type": "function", "function": {
                  "name": "free_heap", "description": "Return free internal heap bytes on this board",
                  "parameters": {"type": "object", "properties": {}}}}]},
        timeout=50)
    if not response.ok:
        raise RuntimeError("model HTTP status " + str(response.status_code))
    return response.json()["choices"][0]["message"]

def run(port, real):
    history = [{"role":"user","content":"Call free_heap once and return only the decimal integer from the tool."}]
    with serial.Serial(port, 115200, timeout=3) as link:
        def read():
            line = link.readline().decode("ascii", "replace").strip()
            if not line or line.startswith("FAIL"):
                raise RuntimeError(line or "serial timeout")
            return line
        def send(line):
            link.write((line+"\n").encode("ascii"))
        until = time.monotonic()+12
        while link.readline().strip() != b"READY":
            if time.monotonic() > until:
                raise RuntimeError("probe not ready")
        send("REAL" if real else "TEST")
        for i in ([0] if real else [-5,-4,-3,-2,-1,*range(1,1001)]):
            if i not in (-1,-2):
                line = read()
                if i in (-5, 0) and line == "READY": line = read()
                if line != f"ASK {i}":
                    raise RuntimeError((i, line))
                if i == -4:
                    send("DISCONNECT")
                elif i != -3:
                    if real:
                        message = chat(history)
                        calls = message.get("tool_calls",[])
                        if len(calls)!=1 or calls[0]["function"]["name"]!="free_heap" or json.loads(calls[0]["function"]["arguments"])!={}:
                            raise RuntimeError("model did not select free_heap")
                        history.append(message)
                    send("CALL")
                    value = read()
                    if not value.startswith("RESULT "):
                        raise RuntimeError(value)
                    value = value[7:]
                    if i == -5:
                        if value != "error": raise RuntimeError("tool failure not propagated")
                    elif not value.isdecimal() or int(value)<=0:
                        raise RuntimeError("invalid tool result")
                    if real:
                        history.append({"role":"tool","tool_call_id":calls[0]["id"],"content":value})
                        if chat(history)["content"].strip()!=value:
                            raise RuntimeError("incorrect model answer")
                    send(value)
                    if read()!="FINAL "+value:
                        raise RuntimeError("answer mismatch")
            if i < 0 and read()!="RECOVERED":
                raise RuntimeError("fault not recovered")
            if i%100==0: print("round",i,"heap",value,flush=True)
        result=read()
        if result.startswith("MEM "):
            print(result)
            result=read()
        if not result.startswith("DONE "): raise RuntimeError(result)
        print(result)
        return dict(item.split("=") for item in result.split()[1:])

if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("port")
    parser.add_argument("--real",action="store_true")
    args=parser.parse_args()
    run(args.port,args.real)
