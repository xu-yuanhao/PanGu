"""Check Linux feature selection against actual installed SDK and CLI consumers."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CASES = {
    "schema-full": ([], [], r"libstdc\+\+|libc\+\+|__cxa_throw"),
    "offline": (["SERVICES_NETWORK", "SERVICES_RESOURCES"],
                ["deepseek", "resources", "mcp_http", "mcp_oauth"],
                r"libcurl|curl_easy_|libgit2|libyaml|libssl|libcrypto"),
    "network": (["SERVICES_NETWORK"], ["deepseek", "mcp_http", "mcp_oauth"], r"libcurl|curl_easy_"),
    "models": (["SERVICES_MODELS"], ["deepseek"], r"pg_deepseek_plugin"),
    "tools": (["SERVICES_TOOLS"], ["tools"], r"pg_file_tools_plugin|pg_execution_tools_plugin"),
    "schema-no-xml": (["SERVICES_SCHEMA"], ["schema"], r"pg_schema_validate|libstdc\+\+|libxml2"),
    "schema": (["SERVICES_SCHEMA"], ["schema"], r"pg_schema_validate|libstdc\+\+"),
    "dynamic": (["SERVICES_DYNAMIC"], [], r"uv_dlopen|uv_dlsym|uv_dlclose"),
    "snapshot": (["SERVICES_RESOURCES", "SERVICES_SNAPSHOT"], ["resources", "snapshot"], r"libgit2|pg_resource_snapshot_create"),
    "git": (["SERVICES_RESOURCES"], ["resources"], r"libgit2|pg_resources_plugin"),
    "stdio": (["SERVICES_MCP"], ["mcp"], r"pg_mcp_stdio_plugin"),
    "http": (["SERVICES_MCP_HTTP"], ["mcp_http", "mcp_oauth"], r"pg_mcp_http_plugin|pg_mcp_oauth_plugin"),
    "mcp": (["SERVICES_MCP", "SERVICES_MCP_HTTP"], ["mcp", "mcp_http", "mcp_client", "mcp_oauth"], r"pg_mcp_"),
    "sqlite": (["AGENT_SQLITE"], [], r"sqlite3_|libsqlite3"),
    "compression": (["AGENT_PI_COMPACTION"], [], r"pg_pi_compaction"),
    "static": (["SERVICES_NETWORK", "SERVICES_DYNAMIC", "SERVICES_TOOLS", "SERVICES_SCHEMA",
                "SERVICES_RESOURCES", "SERVICES_SNAPSHOT", "SERVICES_MCP", "SERVICES_MCP_HTTP", "AGENT_SQLITE",
                "AGENT_PI_COMPACTION"], ["tools", "deepseek", "schema", "resources", "mcp", "mcp_http"],
               r"libcurl|libssl|libcrypto|libstdc\+\+|libgit2|sqlite3_|pg_pi_compaction|uv_dlopen|pg_mcp_"),
}

def run(*args):
    subprocess.run(args, cwd=ROOT, check=True)

def capture(*args):
    return subprocess.check_output(args, cwd=ROOT, text=True, stderr=subprocess.STDOUT)

def check(name, build, jobs):
    disabled, missing, pattern = CASES[name]
    print(f"Testing {name}", flush=True)
    # Explicitly reset independent options when reusing a generator directory.
    options = sorted({key for keys, _, _ in CASES.values() for key in keys})
    flags = [f"-DPANGU_{key}={'OFF' if key in disabled else 'ON'}" for key in options]
    flags.append("-DPANGU_AGENT_CODEMODE_ADAPTER=" + ("OFF" if "SERVICES_DYNAMIC" in disabled else "ON"))
    flags.append("-DCMAKE_DISABLE_FIND_PACKAGE_EXPAT=" + ("TRUE" if name == "schema-no-xml" else "FALSE"))
    flags.append("-DCMAKE_DISABLE_FIND_PACKAGE_LibXml2=" + ("TRUE" if name == "schema-no-xml" else "FALSE"))
    for package, key in (("CURL", "SERVICES_NETWORK"), ("SQLite3", "AGENT_SQLITE")):
        flags.append(f"-DCMAKE_DISABLE_FIND_PACKAGE_{package}={'TRUE' if key in disabled else 'FALSE'}")
    link_map = build / "agent-cli.map"
    run("cmake", "-S", ROOT, "-B", build, "-DPANGU_BUILD_AGENT=ON",
        f"-DPANGU_AGENT_LINK_MAP={link_map}",
        "-DPANGU_BUILD_TUI=OFF", "-DPANGU_SERVICES_HOST_ONLY=OFF", "-DBUILD_TESTING=OFF",
        "-DPANGU_INSTALL_DURABLE=OFF", "-DPANGU_SERVICES_CODEMODE=OFF", *flags)
    run("cmake", "--build", build, "-j", jobs)
    with tempfile.TemporaryDirectory(prefix="pangu-sdk-") as tmp:
        prefix = Path(tmp) / "prefix"
        run("cmake", "--install", build, "--prefix", prefix)
        cli = prefix / "bin/pangu_agent_cli"
        archives = list(prefix.rglob("libpangu*.a"))
        names = {a.name for a in archives}
        assert_archives = {"libpangu_core.a", "libpangu_agent.a", "libpangu_agent_app.a",
                           "libpangu_services.a"}
        if not assert_archives <= names:
            raise RuntimeError(f"missing {assert_archives - names}")
        forbidden = {"libpangu_tui.a", "libpangu_tui_plugin.a", "libpangu_agent_durable.a"}
        forbidden.update(f"libpangu_services_{m}.a" for m in missing)
        if forbidden & names:
            raise RuntimeError(f"unexpected installed archives {forbidden & names}")
        # ldd includes system library dependencies; use readelf to identify direct links.
        links = capture("readelf", "-d", cli)
        symbols = capture("nm", "-g", cli, *archives)
        link_inputs = link_map.read_text()
        match = re.search(pattern, links + symbols + link_inputs)
        if match:
            raise RuntimeError(f"{name} left {match.group()} in the installed closure")
        libs = capture("ldd", cli)
        if "not found" in libs:
            raise RuntimeError(libs)
        if re.search(r"lib(?:std)?c\+\+|__cxa_throw|__gxx_personality", libs + symbols + link_inputs):
            raise RuntimeError(f"{name} has a direct, static or transitive C++ dependency")
        if "SERVICES_SCHEMA" in disabled:
            if any("PG_SCHEMA_REGEX" in path.read_text() for path in prefix.rglob("PanGuServicesTargets.cmake")):
                raise RuntimeError("Schema-disabled export still needs PCRE2")
        elif "pg_schema_check" not in symbols:
            raise RuntimeError("missing validator in installed SDK")
        if re.search(pattern, libs):
            raise RuntimeError(libs)
        if name == "network" and re.search(r"libssl|libcrypto", libs):
            print("Transitive TLS remains in the network-off build with resources:", libs)
        if name == "static" and (prefix / "include/pangu/tui").exists():
            raise RuntimeError("TUI headers installed when TUI is disabled")
        consumer = Path(tmp) / "consumer"
        run("cmake", "-S", ROOT / "tests/integration/agent-consumer", "-B", consumer,
            f"-DCMAKE_PREFIX_PATH={prefix}", *flags[-3:])
        run("cmake", "--build", consumer, "-j", jobs)
        run("ctest", "--test-dir", consumer, "--output-on-failure", "--no-tests=error")
        print(f"PASS {name}", flush=True)

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cases", nargs="*")
    parser.add_argument("-j", default="4")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build/module-matrix")
    args = parser.parse_args()
    for key in args.cases or CASES:
        if key not in CASES:
            parser.error(f"unknown case {key}")
        check(key, args.build_dir.resolve(), args.j)
