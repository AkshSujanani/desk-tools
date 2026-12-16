#!/usr/bin/env python3
"""Stands in for claude, codex and agy: same streams, no quota.

Any line "SH: <command>" in a prompt is executed, everything else is ignored.
"""
import json, os, re, subprocess, sys

me = os.path.basename(sys.argv[0])
args = sys.argv[1:]


def emit(**event):
    print(json.dumps(event), flush=True)


def commands(text):
    return re.findall(r"^SH: (.*)$", text, re.M)


def shell(cmd):
    p = subprocess.run(cmd, shell=True, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout


if "--version" in args or "status" in args:
    print(f"fake {me}")
elif me == "claude":
    prompt = sys.stdin.read()
    emit(type="system", subtype="init", session_id="claude-session")
    if "BOOM" in prompt:
        sys.exit("claude: quota exhausted")
    emit(type="rate_limit_event", rate_limit_info={"unifiedWindows": {"five_hour": {"utilization": 0.12}, "seven_day": {"utilization": 0.75}}})
    for c in commands(prompt):
        emit(type="assistant", message={"content": [{"type": "tool_use", "name": "Bash", "input": {"command": c}}]})
        code, out = shell(c)
        if code:
            emit(type="user", message={"content": [{"type": "tool_result", "is_error": True, "content": out or "failed"}]})
    text = "resumed " * ("--resume" in args) + "claude **finished**"
    emit(type="assistant", message={"content": [{"type": "text", "text": text}]})
    emit(type="result", is_error=False, result=text)
elif me == "codex":
    prompt = sys.stdin.read()
    if 'model_provider="llamacpp"' in args:
        assert 'model_providers.llamacpp.base_url="http://127.0.0.1:8080/v1"' in args
        assert 'model_providers.llamacpp.wire_api="responses"' in args
        assert args[args.index("-m")+1] == "local"
    elif os.environ.get("CLI_SWARM_ORCHESTRATOR") == "local" or "local.txt" in prompt and os.environ.get("CLI_SWARM_WORKER"):
        sys.exit("expected llama.cpp")
    emit(type="thread.started", thread_id="codex-session")
    if prompt.endswith("DELEGATE LOCAL\n"):
        def option(name):
            return json.loads(next(a.split("=", 1)[1] for a in args if a.startswith("mcp_servers.swarm." + name + "=")))
        request = {"jsonrpc":"2.0", "id":1, "method":"tools/call", "params":{"name":"swarm", "arguments":{
            "action":"delegate", "worker":"local", "message":"SH: echo local > local.txt"}}}
        reply = subprocess.check_output([option("command"), *option("args")], input=json.dumps(request)+"\n", text=True)
        assert not json.loads(reply)["result"].get("isError")
    for c in commands(prompt):
        emit(type="item.started", item={"type": "command_execution", "command": c})
        code, out = shell(c)
        emit(type="item.completed", item={"type": "command_execution", "command": c, "exit_code": code, "aggregated_output": out})
    text = "resumed " * ("resume" in args) + "codex finished"
    emit(type="item.completed", item={"type": "agent_message", "text": text})
    emit(type="turn.completed", usage={})
else:
    emit(event="init", conversation_id="agy-conversation")
    step = 0
    for line in sys.stdin:
        text = json.loads(line)["message"]["content"]
        with open(os.environ["FAKE_AGY_LOG"], "a") as f:
            f.write(text + "\n=====\n")
        for c in commands(text):
            code, out = shell(c)
            step += 1
            emit(event="step_update", step_update={"step_index": step, "state": "DONE", "step_type": "tool", "tool_name": "run_command",
                 "tool_info": {"parameters": {"CommandLine": c}, "output": f"Command exited with code {code}.\n\n{out}"}})
        step += 1
        reply = "Noted: " + " ".join(text.split("\n")[-1].split()[:6]) if "finished" not in text else "I saw it finish."
        for part in (reply[:5], reply[5:]):
            emit(event="step_update", step_update={"step_index": step, "state": "ACTIVE", "step_type": "agent_response", "text_delta": part})
        emit(event="step_update", step_update={"step_index": step, "state": "DONE", "step_type": "agent_response"})
        emit(event="result", result={"status": "SUCCESS"})
