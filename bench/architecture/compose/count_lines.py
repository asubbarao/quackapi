import glob, pathlib

for f in glob.glob("/tmp/program/*.csv"):
    print(pathlib.Path(f).stem, sum(1 for _ in open(f)) - 1, sep=",")
