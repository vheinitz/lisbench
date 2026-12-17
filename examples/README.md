# Examples

Start the LIS simulator, then the instrument in a second terminal:

```console
lisbench sim examples/lis.yaml
lisbench sim examples/instrument.yaml --trace
```

The same without scenario files:

```console
lisbench sim --role computer --endpoint tcp-listen://:15000 --answer-queries examples/orders.astm --serve
lisbench sim --endpoint tcp://127.0.0.1:15000 --send examples/results.astm --send examples/query.astm --receive --trace
```

Over a serial line (instrument on /dev/ttyUSB0, 9600 8N1):

```console
lisbench sim --endpoint "serial:/dev/ttyUSB0?baud=9600" --send examples/results.astm --trace
```

Fault injection from the command line: `--fault ack:2:nak` (answer the
second frame with NAK), `--fault frame:every3:corrupt`, `--fault eot:all:drop`,
`--fault ack:1:delay:20000`.

## Rule-based scenarios

`scenarios/*.yaml` make a running session (`lisbench serve`) misbehave in
one particular way while a test runs (docs/spec/features.md, 9.12). With the
files in `scenarios/` of the data directory and a session `lis` running:

```console
curl -H "Authorization: Bearer $TOKEN" -d '{"name": "lis", "file": "busy.yaml"}' localhost:8770/api/session/scenario
# ... the test drives the program under test ...
curl -H "Authorization: Bearer $TOKEN" "localhost:8770/api/session/scenario?name=lis&wait=30"
```

## Monitor

The instrument connects to the monitor on port 15001, the monitor connects
to the LIS on 15000 and shows everything decoded:

```console
lisbench sim examples/lis.yaml
lisbench monitor --a tcp-listen://:15001 --b tcp://127.0.0.1:15000 --labels instrument,lis \
                 --watch "R.abnormal_flags == H" --save session.jsonl
lisbench sim --endpoint tcp://127.0.0.1:15001 --send examples/results.astm
lisbench monitor --replay session.jsonl --decode
```

Between two serial ports (instrument on ttyUSB0, LIS on ttyUSB1), or as a
passive tap on the two receive lines of a Y cable with `--tap`:

```console
lisbench monitor --a "serial:/dev/ttyUSB0?baud=9600" --b "serial:/dev/ttyUSB1?baud=9600"
```

All messages here are synthetic.
