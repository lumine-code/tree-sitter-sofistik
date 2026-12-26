# tree-sitter-sofistik

Parses SOFiSTiK CADINP input with Tree-sitter.

> **NOTE**: This package is not an official SOFiSTiK product and is not affiliated with or endorsed by SOFiSTiK AG.

## Features

- **Grammars**: provides Tree-sitter grammars for CADINP input and sofistik.def configuration files.
- **Context**: restricts commands and items to the program that owns them.
- **Scope directives**: treats `$PROG` as a module context marker for include fragments rather than an executable program.
- **Include fragments**: provides AQUA, SOFIMSHC, SOFILOAD, DECREATOR and TENDON variants for records without a PROG header.
- **Module lifetime**: keeps module context across repeated `END` records until the next root directive.
- **Transparent preprocessing**: preserves the active module across definition and conditional markers.
- **Structure**: exposes programs, commands, records, control flow, CDB statements, TEXT, and PICT blocks.
- **Tolerant diagnostics**: represents incomplete strings and orphan terminators with named nodes instead of parser recovery.
- **Program recovery**: ends an unterminated input block at the next root directive so later modules keep their own scope.
- **Values**: preserves numbers, strings, formatted values, positional references, and recursively nested variables.
- **Generated schema**: derives its accepted vocabulary from the pinned `@lumine-code/sofistik-schema` package.
- **Bindings**: supports Node-API, source, and WebAssembly builds.

## Installation

```sh
npm install tree-sitter @lumine-code/tree-sitter-sofistik
```

## Usage

```js
const Parser = require("tree-sitter");
const SOFiSTiK = require("@lumine-code/tree-sitter-sofistik");

const parser = new Parser();
parser.setLanguage(SOFiSTiK);
const tree = parser.parse("+PROG AQUA\nHEAD Example\nEND\n");
```

For table cells, query `(table_row value: (_) @cell)` or use `row.childrenForFieldName("value")`. The parser no longer exposes the `_value` supertype. Use concrete node types such as `(number)` and `(unit)` to select a particular kind of value across records.

Select `SOFiSTiK.def` to parse `sofistik.def` configuration files:

```js
parser.setLanguage(SOFiSTiK.def);
const definitions = parser.parse("[SOFiSTiK]\nSOFISTIK_C=49\n");
```

Definition files split assignments at the first `=`. Leading indentation is ignored, but whitespace before `=` belongs to the key and the entire remainder is a literal value, including whitespace, `#`, `;`, quotes, and additional `=` signs. Bracketed section headers have their own nodes. Lines without `=` are ignored by SOFiSTiK and represented as `comment` nodes.

## Building

```sh
npm install
npm run build:wasm
npm run test:wasm
npm test
npm run test:fuzz
```

`npm run build` compiles the checked-in C sources and does not require development dependencies or regenerate parser files. Regenerate the C parser, node types, scanner tables, and schema provenance explicitly after advancing the pinned schema package or changing the grammar:

```sh
npm run generate
npm run check:generated
```

The compact `src/schema.h` scanner tables derive commands and items from `getGrammarVocabulary()`. They also record enum words that overlap command names or an item name in an explicit `ITEM=value` assignment so the parser can distinguish those roles. `schema/provenance.json` records the exact schema commit and the complete schema and grammar-vocabulary digests. The complete versioned schema lives in `@lumine-code/sofistik-schema`.

The native and WebAssembly regression suites share fixtures for Unicode content, table and command boundaries, and incremental edits. Complexity checks count lexer advances and parser steps so failed TEXT substitutions and edits in large record groups are tested independently of machine speed.

An `input_block` contains `program_body_group` nodes grouping up to 64 body elements, followed by its terminator. These groups are storage boundaries, not CADINP scopes; consumers looking for statements should traverse descendants instead of assuming their immediate parent is `input_block`. Visible groups let Tree-sitter skip unchanged parts during changed-range comparison as well as parsing. Group boundaries may move after edits.

A table command keeps its header in the `record` field of `command`. Its `table_body_group` children hold up to 64 body elements each, with a `record` field for each table row and an `auxiliary` field for each preprocessor directive. Rows starting on an indented line include the indentation in their range. Their value fields still start at the first character of each value. Like program body groups, these nodes can move after edits and do not affect CADINP scope.

`npm run build:wasm` builds the base parser, the independent `def/sofistik-def.wasm` configuration parser, and all five include variants. It uses the ecosystem manager's pinned CLI when present and the same exact repository pin elsewhere. The configuration grammar lives in `def/grammar.js` and exposes the language name `sofistik_def`. Include variants live under `include/<module>` and reuse the root generated parser and scanner through small C wrappers. Their `src/grammar.json` files supply build names; syntax is inherited from the root `grammar.js`, so no separate generated parser tables need maintaining.

An include variant begins in its module's context: `aqa.include` uses AQUA, `msh.include` uses SOFIMSHC, `lfd.include` uses SOFILOAD, `dsn.include` uses DECREATOR, and `spt.include` or `tnd.include` uses TENDON. Explicit `PROG` and `$PROG` directives override that initial context, while `APPLY`, `SYS` and unknown modules clear it. Repeated `END` records preserve the selected module as they do in ordinary CADINP input. The shared syntax retains the Tree-sitter language name `sofistik` in every variant.

`SYS` command lines, including `+SYS`, `-SYS` and `*SYS`, remain shell text through the physical line ending: dollar filename patterns, comment markers, semicolons and `$$` are literal text. `APPLY` filenames also remain text, while retaining ordinary CADINP comments and semicolon separators. Both preserve quoted strings and `$(...)` substitutions as child nodes.

The Node tests check fresh and incremental program and command selections against the shared `cadinp-structure.json` corpus distributed by `sofistik-schema`. The language server checks the same sources and expectations without depending on the parser at runtime.

An installed SOFiSTiK example tree can be checked without vendoring it by running `npm run test:corpus -- <directory>` or setting `SOFISTIK_CORPUS`. Add repeatable `--fallback-encoding <encoding>` options for legacy files and `--structure` when refreshing the recorded structural coverage snapshot.

## Contributing

Got ideas to make this package better, found a bug, or want to help add new features? Just drop your thoughts on GitHub. Any feedback is welcome!
