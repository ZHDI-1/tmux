"""Locate malformed UTF-8 in raw outer streams of declared UTF-8 fixtures."""
import argparse
import json
from pathlib import Path


def invalid_spans(data):
    base=0
    found=[]
    while base<len(data):
        try:
            data[base:].decode("utf-8")
        except UnicodeDecodeError as exc:
            start=base+exc.start
            end=base+exc.end
            found.append(dict(start=start,end=end,reason=exc.reason,
                malformed_hex=data[start:end].hex(" "),
                following_hex=data[end:end+16].hex(" "),
                followed_by_escape=data[end:end+1]==b"\x1b"))
            base=end
        else:
            break
    return found


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths",nargs="+",type=Path)
    args=parser.parse_args()
    results={}
    for path in args.paths:
        data=path.read_bytes()
        results[str(path)]=dict(bytes=len(data),invalid_spans=invalid_spans(data))
    print(json.dumps(results,indent=2))


if __name__=="__main__":
    main()
