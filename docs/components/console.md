# OBS Python console bridge

Load [`synthobs_console.py`](../../plugin/synthobs/synthobs_console.py) through
**Tools → Scripts → +** in OBS. The bridge imports the tested engine and uses
`apply_command` for `/mode`, `/transducer`, `/swo`, and `/dashboard`.

Enter the following in the console command field and click **Run command** to preview the seven-layer Awareness dashboard plan.

```text
/dashboard plan --name=Awareness
```

See the [usage guide](../usage.md) for OBS setup and the
[command grammar](../command-grammar.md) for plan and build behavior.
The [dashboard tests](../../tests/test_interaction_and_layers.py) exercise the
preview outside OBS.
