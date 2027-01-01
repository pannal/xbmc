#!/usr/bin/env python3
"""An early prime that starts while a display-switch bridge is running replaces it.

Runs the production sink state machine (through the long-pause fixture's harness) with a
bridge active, sends EARLYPRIME for the next file and checks that the bridge is stopped and
its credit cleared, so the following timeouts write early-prime bursts into the new sink.
"""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("long_pause", TOOLS / "test-activeae-long-pause.py")
LONG_PAUSE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(LONG_PAUSE)
AE = LONG_PAUSE.AE

STUBS = [
    ("template<class T> struct CPayloadWrap : CPayloadWrapBase {T* GetPlayload(){return nullptr;}};",
     "template<class T> struct CPayloadWrap : CPayloadWrapBase {T value;T* GetPlayload(){return &value;}};"),
    ("void StopEarlyPrime(const char*){assert(!m_earlyActive);}",
     "void StopEarlyPrime(const char*){m_earlyActive=false;}"),
    ("bool StartEarlyPrime(){assert(false);return false;}",
     "bool StartEarlyPrime(){assert(!m_sink && m_state==S_TOP_UNCONFIGURED);m_earlyActive=true;"
     "m_sink=std::make_unique<Transport>(Transport{&transport});"
     "m_state=S_TOP_CONFIGURED_IDLE;m_extTimeout=0ms;return true;}"),
    ("bool WriteEarlyBurst(){assert(false);return false;}",
     "int earlyWrites=0,bridgeWrites=0,bridgeStops=0;\n"
     "  bool WriteEarlyBurst(){assert(m_earlyActive && m_sink);++earlyWrites;return true;}"),
    ("bool NeedIECPacking(){assert(false);return true;}", "bool NeedIECPacking(){return true;}"),
    ("bool WriteBridgeBurst(){assert(false);return false;}",
     "bool WriteBridgeBurst(){assert(m_bridgeActive && m_sink);++bridgeWrites;return true;}"),
    ("void StopBridge(const char*){assert(!m_bridgeActive);}",
     "void StopBridge(const char*){if(!m_bridgeActive)return;m_bridgeActive=false;m_bridgeKept=false;"
     "++bridgeStops;}"),
]

MAIN = r"""
int main(){
  for(bool kept:{false,true}){
    now=0ms;CActiveAE engine;auto& sink=engine.sink;
    // A display-switch bridge of the previous file plays into its own open sink.
    sink.m_state=S_TOP_CONFIGURED_IDLE;sink.m_extStreaming=false;
    sink.m_bridgeActive=true;sink.m_bridgeKept=kept;sink.m_bridgeCreditMs=kept?400:0;
    sink.Tick(1ms);
    assert(sink.bridgeWrites==1 && sink.earlyWrites==0);
    Message msg;
    auto wrap=std::make_unique<CPayloadWrap<EarlyPrimeData>>();
    wrap->value.device="ALSA:hdmi";wrap->value.file="next.mkv";wrap->value.source="test";
    wrap->value.silence.resize(2);
    msg.payloadObj=std::move(wrap);
    sink.StateMachine(CSinkControlProtocol::EARLYPRIME,&sink.m_controlPort,&msg);
    assert(sink.m_earlyActive && sink.m_state==S_TOP_CONFIGURED_IDLE);
    assert(!sink.m_bridgeActive && !sink.m_bridgeKept && sink.bridgeStops==1);
    assert(sink.m_bridgeCreditMs==0 && sink.transport.closes==1);
    sink.Tick(2ms);sink.Tick(3ms);
    assert(sink.earlyWrites==2 && sink.bridgeWrites==1);
  }
  std::cout<<"early prime replaces a running display-switch bridge\n";
}
"""


def harness(sink, engine):
    source = LONG_PAUSE.with_queued_audio(LONG_PAUSE.harness(sink, engine), sink)
    for old, new in STUBS:
        assert source.count(old) == 1, old
        source = source.replace(old, new)
    main = source.index("static bool configured(")
    return source[:main] + MAIN


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--negative-control", action="store_true")
    args = parser.parse_args()
    sink = (AE / "ActiveAESink.cpp").read_text()
    engine = (AE / "ActiveAE.cpp").read_text()
    fix = '          StopBridge("early");\n'
    assert fix in sink
    variants = [("production", sink)]
    if args.negative_control:
        variants.append(("bridge-survives-early-prime", sink.replace(fix, "")))
    with tempfile.TemporaryDirectory(prefix="ae-early-bridge-") as directory:
        root = Path(directory)
        for name, impl in variants:
            source, binary = root / (name + ".cpp"), root / name
            source.write_text(harness(impl, engine))
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            str(source), "-o", str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if name == "production":
                print(result.stdout, end="")
                if result.returncode:
                    print(result.stderr, end="")
                result.check_returncode()
            else:
                assert result.returncode != 0 and "Assertion" in result.stderr, (name, result.stderr)
                print(name + ": rejected")


if __name__ == "__main__":
    main()
