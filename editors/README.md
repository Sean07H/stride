# Editor support

## VS Code (syntax highlighting)

Install the `editors/vscode/` folder as a development extension:

```sh
code --install-extension editors/vscode
# or: copy editors/vscode to ~/.vscode/extensions/stride-vscode
```

Restart VS Code; `.stride` files get Stride highlighting
(keywords, field types, builtins, declarations, comments).

## Other editors

Any editor accepting TextMate grammars can use
`editors/vscode/stride.tmLanguage.json` directly
(scope `source.stride`, extensions `.stride`).

## LSP-lite

There is no language server yet. The cheap substitute is
`stride.py` itself: `python3 stride.py compile file.stride -o /tmp/x`
performs full parse + checker validation with line-numbered
diagnostics, which most editors surface via a problem-matcher
task. A minimal `tasks.json` problem matcher pattern:

`^error: .*line (\d+).*` — or simply run and read stderr.
