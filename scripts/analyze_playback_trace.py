"""Summarize bounded TFV_TRACE_PATH events without GPU readbacks or media access."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path


def stats(values):
    if not values:
        return {"samples": 0, "p50Ms": None, "p95Ms": None, "maxMs": None}
    values = sorted(value / 1000 for value in values)
    return {"samples": len(values), "p50Ms": values[int((len(values) - 1) * .5)],
            "p95Ms": values[int((len(values) - 1) * .95)], "maxMs": values[-1]}


def summarize(events):
    groups = defaultdict(dict)
    counts = Counter(event["stage"] for event in events)
    for event in events:
        if event["request"]:
            groups[event["request"]].setdefault(event["stage"], event["tUs"])
    def duration(start, end):
        return stats([stages[end] - stages[start] for stages in groups.values()
                      if start in stages and end in stages and stages[end] >= stages[start]])
    audio = defaultdict(list)
    pending = {}
    for event in events:
        stage = event["stage"]
        for operation in ("audio.setup", "audio.stop"):
            if stage == operation + ".begin":
                pending[operation] = event["tUs"]
            elif stage == operation + ".end" and operation in pending:
                audio[operation].append(event["tUs"] - pending.pop(operation))
    presented = [event["tUs"] for event in events if event["stage"] == "present.queued"]
    return {
        "counts": dict(counts),
        "inputToGui": duration("input", "gui.accepted"),
        "inputToPresentationQueue": duration("input", "present.queued"),
        "workerQueueWait": duration("request", "worker.begin"),
        "foregroundDecode": stats([stages["decode.end"] - stages["decode.begin"]
                                   for stages in groups.values()
                                   if "worker.begin" in stages and "decode.end" in stages]),
        "audioSetup": stats(audio["audio.setup"]), "audioStop": stats(audio["audio.stop"]),
        "maxPresentationGapMs": max((b-a for a, b in zip(presented, presented[1:])), default=0) / 1000,
        "pixelBytesConstructed": sum(event["value"] for event in events if event["stage"] == "pixels.end"),
        "uploadBytesEnqueued": sum(event["value"] for event in events if event["stage"] == "upload.enqueued"),
    }


def summarize_opens(events):
    by_request = defaultdict(list)
    by_stage = defaultdict(list)
    for event in events:
        by_request[event["request"]].append(event)
        by_stage[event["stage"]].append(event)

    def ms(start, end):
        if start is None or end is None or end["tUs"] < start["tUs"]:
            return None
        return (end["tUs"] - start["tUs"]) / 1000

    result = []
    opens = by_stage["open.request"]
    for i, request in enumerate(opens):
        stages = defaultdict(list)
        for event in by_request[request["request"]]:
            stages[event["stage"]].append(event)

        def first(stage):
            return next(iter(stages[stage]), None)

        def total(stage):
            # Retries have separate begin/end pairs. Stage timings may overlap.
            pairs = zip(stages[stage + ".begin"], stages[stage + ".end"])
            values = [ms(begin, end) for begin, end in pairs]
            return sum(values) if values and None not in values else None

        accepted = first("open.firstAccepted")
        # A restored target or a quick follow-up seek can replace frame zero
        # before Qt draws. Match any accepted frame for this media open by its
        # request serial, and stop looking when the next source starts.
        next_open = opens[i + 1]["tUs"] if i + 1 < len(opens) else float("inf")
        accepted_serials = {event["request"] for event in by_stage["gui.accepted"]
                            if accepted and accepted["tUs"] <= event["tUs"] < next_open}
        presented = next((event for event in by_stage["present.queued"]
                          if event["request"] in accepted_serials and event["tUs"] < next_open), None)
        ready = first("open.videoReady")
        queued = first("open.workerQueued")
        result.append({
            "request": request["request"], "project": bool(request["value"]),
            "failed": bool(stages["open.failed"]), "superseded": bool(stages["open.superseded"]),
            "backend": ("D3D11VA" if ready["value"] else "Software") if ready else None,
            "softwareRetries": len(stages["open.retrySoftware"]),
            "firstAcceptedFrame": accepted["frame"] if accepted else None,
            "firstQueuedFrame": presented["frame"] if presented else None,
            "requestToWorkerQueueMs": ms(request, queued),
            "workerWaitMs": ms(queued, first("open.workerBegin")),
            "demuxMs": total("open.demux"), "streamProbeMs": total("open.probe"),
            "codecSetupMs": total("open.codec"), "hardwareDeviceMs": total("open.device"),
            "sequenceProbeMs": total("open.sequence"),
            "initialDecodeMs": total("decode"), "gpuDownloadMs": total("download"),
            "pixelConstructionMs": total("pixels"), "audioPreparationMs": total("open.audio"),
            "requestToVideoReadyMs": ms(request, ready),
            "requestToGuiReadyMs": ms(request, first("open.guiReady")),
            "requestToFirstAcceptedMs": ms(request, accepted),
            "requestToFirstPresentationQueueMs": ms(request, presented),
        })
    app_begin = next(iter(by_stage["app.begin"]), None)
    ui_ready = next(iter(by_stage["app.uiReady"]), None)
    return {"appInitializationMs": ms(app_begin, ui_ready), "requests": result}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    trace = json.loads(args.trace.read_text(encoding="utf-8"))
    if trace.get("schema") != 1:
        raise SystemExit("Unsupported trace schema")
    events = sorted(trace["events"], key=lambda event: event["tUs"])
    windows = []
    begin = None
    for event in events:
        if event["stage"] == "measure.begin":
            begin = event
        elif event["stage"] == "measure.end" and begin:
            selected = [item for item in events if begin["tUs"] <= item["tUs"] <= event["tUs"]]
            windows.append({"audioEnabled": bool(begin["value"]), **summarize(selected)})
            begin = None
    result = {"trace": str(args.trace), "complete": trace["droppedEvents"] == 0,
              "droppedEvents": trace["droppedEvents"], "events": len(events),
              "presentationMarker": "queued for presentation, not physical monitor display",
              "opening": summarize_opens(events), "overall": summarize(events), "measurementWindows": windows}
    output = json.dumps(result, indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8")
    print(output, end="")


if __name__ == "__main__":
    main()
