const assert = require("node:assert/strict");

function pointAt(source, index) {
  const prefix = source.slice(0, index);
  return { row: prefix.split("\n").length - 1, column: index - prefix.lastIndexOf("\n") - 1 };
}

function editTree(tree, before, after) {
  let start = 0;
  while (start < before.length && start < after.length && before[start] === after[start]) start++;
  let suffix = 0;
  while (
    suffix < before.length - start &&
    suffix < after.length - start &&
    before[before.length - suffix - 1] === after[after.length - suffix - 1]
  )
    suffix++;
  const oldEnd = before.length - suffix;
  const newEnd = after.length - suffix;
  tree.edit({
    startIndex: start,
    oldEndIndex: oldEnd,
    newEndIndex: newEnd,
    startPosition: pointAt(before, start),
    oldEndPosition: pointAt(before, oldEnd),
    newEndPosition: pointAt(after, newEnd),
  });
}

function snapshot(node) {
  return [node.type, node.startIndex, node.endIndex, node.children.map(snapshot)];
}

function texts(tree, type) {
  return tree.rootNode.descendantsOfType(type).map((node) => node.text);
}

function release(...resources) {
  for (const resource of resources) resource?.delete?.();
}

function isLog(message, event) {
  return message === event || message.startsWith(`${event} `);
}

function registerParserRegressions(test, createParser) {
  test("keeps unit groups and unary signs inside their expression operands", () => {
    const parser = createParser();
    const unit = "[kN/(m²*K)]";
    const parts = ["1" + unit, "2" + unit, "3" + unit];
    const tree = parser.parse(
      "+PROG TEMPLATE\n" +
        "LET#v (#x-2.5/-.4+#y*-1.E-3) MAX(1,-2) (3[kN/(m²*K)])\n" +
        "LET#g (" +
        parts.join(" ") +
        ")\nEND\n",
    );
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "expression_number"), [
        "2.5",
        "-.4",
        "-1.E-3",
        "1",
        "-2",
        "3",
        "1",
        "2",
        "3",
      ]);
      assert.deepEqual(texts(tree, "expression_unit"), [unit, unit, unit, unit]);
      assert.deepEqual(texts(tree, "generator_part"), parts);
    } finally {
      release(tree, parser);
    }
  });

  test("separates arithmetic operands and units without splitting generator parts", () => {
    const parser = createParser();
    const source =
      "+PROG TEMPLATE\n" +
      "LET#v #x/2+3.5E-3*4[mm] -156.[mm] #x>5\n" +
      "LET#y (MAX(#a(#i+6),.5[m])+7.[mm]/8) (9[kN m])\n" +
      "LET#g (10[mm] 11+#id2*12[mm] 1.E-2[mm])\nEND\n";
    const tree = parser.parse(source);
    let updated;
    let fresh;
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "number"), ["2", "3.5E-3", "4", "-156.", "5"]);
      assert.deepEqual(texts(tree, "expression_number"), [
        "6",
        ".5",
        "7.",
        "8",
        "9",
        "10",
        "11",
        "12",
        "1.E-2",
      ]);
      assert.deepEqual(texts(tree, "expression_unit"), [
        "[m]",
        "[mm]",
        "[kN m]",
        "[mm]",
        "[mm]",
        "[mm]",
      ]);
      assert.deepEqual(texts(tree, "generator_part"), ["10[mm]", "11+#id2*12[mm]", "1.E-2[mm]"]);
      const after = source.replace("11+#id2*12[mm]", "11.5E+2[kN/m²]");
      editTree(tree, source, after);
      updated = parser.parse(after, tree);
      fresh = parser.parse(after);
      assert.equal(updated.rootNode.hasError, false);
      assert.deepEqual(snapshot(updated.rootNode), snapshot(fresh.rootNode));
      assert.ok(texts(updated, "expression_number").includes("11.5E+2"));
      assert.ok(texts(updated, "expression_unit").includes("[kN/m²]"));
    } finally {
      release(fresh, updated, tree, parser);
    }
  });

  test("distinguishes 2026 and 2027 commands from their items and values", () => {
    const parser = createParser();
    const tree = parser.parse(
      "+PROG COMPOSITE\nMLAW MODE AUTO\nRREF LCR 1\nEND\n" +
        "+PROG SLAB\nTASK TYPE DEFL\nSTIF TYPE SEFF\nEND\n" +
        "+PROG SOFIMSHC\nSPTL NR 1 MNR 2\nEND\n",
    );
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "module_name"), ["COMPOSITE", "SLAB", "SOFIMSHC"]);
      assert.deepEqual(texts(tree, "command_name"), ["MLAW", "RREF", "TASK", "STIF", "SPTL"]);
      assert.deepEqual(texts(tree, "item_name"), ["MODE", "LCR", "TYPE", "TYPE", "NR", "MNR"]);
      assert.deepEqual(texts(tree, "bare_value"), ["AUTO", "DEFL", "SEFF"]);
    } finally {
      release(tree, parser);
    }
  });

  test("keeps explicit values which share an item name in the preceding item sequence", () => {
    const parser = createParser();
    try {
      for (const [body, items, values] of [
        ["EIGE TEMP 20 RH = TeMp", ["TEMP", "RH"], ["TeMp"]],
        ["EIGE RH=TEMP TEMP\n- 20", ["RH", "TEMP"], ["TEMP", "-"]],
        ["EIGE REL=TEMP 20", ["REL", "TEMP"], []],
        ["EIGE RH=TEMP=20", ["RH", "TEMP"], []],
        ["EIGE RH == TEMP 20", ["RH", "TEMP"], []],
        ["EIGE RH='TEMP' TEMP 20", ["RH", "TEMP"], []],
      ]) {
        const tree = parser.parse(`+PROG AQB\n${body}\nEND\n`);
        try {
          assert.equal(tree.rootNode.hasError, false, body);
          assert.deepEqual(texts(tree, "item_name"), items, body);
          assert.deepEqual(texts(tree, "bare_value"), values, body);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("updates explicit assignments after edits on either side of the equals sign", () => {
    const parser = createParser();
    const sources = [
      "EIGE TEMP 20 RH = TEMP",
      "EIGE TEMP 20 RH = TROP",
      "EIGE TEMP 20 REL = TEMP",
      "EIGE TEMP 20 RH = TEMP",
      "EIGE TEMP 20 RH TEMP",
      "EIGE TEMP 20 RH=TEMP",
    ].map((body) => `+PROG AQB\n${body}\nEND\n`);
    let source = sources[0];
    let tree = parser.parse(source);
    try {
      for (const nextSource of sources.slice(1)) {
        editTree(tree, source, nextSource);
        const incremental = parser.parse(nextSource, tree);
        const fresh = parser.parse(nextSource);
        try {
          assert.equal(incremental.rootNode.hasError, false, nextSource);
          assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), nextSource);
        } catch (error) {
          release(incremental);
          throw error;
        } finally {
          release(fresh);
        }
        release(tree);
        tree = incremental;
        source = nextSource;
      }
    } finally {
      release(tree, parser);
    }
  });

  test("recognizes legacy BLOCK directives with the existing preprocessor tree shape", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        const source = [
          "$BLOCK BEG1",
          "\t$block\tEnd001 $ ordinary comment",
          "  $BlOcK SeT9999 ! another comment",
          "$BLOCK SET0",
        ].join(newline);
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.deepEqual(texts(tree, "preprocessor_keyword"), [
            "$BLOCK",
            "$block",
            "$BlOcK",
            "$BLOCK",
          ]);
          assert.deepEqual(texts(tree, "preprocessor_name"), ["BEG1", "End001", "SeT9999", "SET0"]);
          for (const directive of tree.rootNode.descendantsOfType("preprocessor_directive")) {
            assert.equal(directive.childForFieldName("keyword").type, "preprocessor_keyword");
            assert.equal(directive.childForFieldName("argument").type, "preprocessor_name");
          }
          assert.deepEqual(texts(tree, "comment"), ["$ ordinary comment", "! another comment"]);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps BLOCK directives transparent to module, command and table contexts", () => {
    const parser = createParser();
    const source = [
      "$BLOCK BEG1",
      "+PROG SOFIMSHA",
      "NODE NO X Y Z",
      "1 0 0 0",
      "$BLOCK SET2",
      "2 1 2 3",
      "NODE 3 X 0 Y 0 Z 0",
      "$BLOCK SET3",
      "4 1 2 3",
      "END",
      "$BLOCK END1",
      "+PROG TEMPLATE",
      "IF 1",
      "$BLOCK SET1",
      "ENDIF",
      "END",
    ].join("\n");
    let tree;
    try {
      tree = parser.parse(source);
      assert.equal(tree.rootNode.hasError, false, tree.rootNode.toString());
      assert.deepEqual(texts(tree, "module_name"), ["SOFIMSHA", "TEMPLATE"]);
      assert.deepEqual(texts(tree, "command_name"), ["NODE", "NODE"]);
      assert.deepEqual(texts(tree, "table_row"), ["1 0 0 0\n", "2 1 2 3\n"]);
      assert.deepEqual(texts(tree, "implicit_record"), ["4 1 2 3\n"]);
      const commands = tree.rootNode.descendantsOfType("command");
      const tableGroup = commands[0].descendantsOfType("table_body_group")[0];
      assert.equal(tableGroup.childForFieldName("auxiliary").text, "$BLOCK SET2\n");
      assert.equal(commands[1].childrenForFieldName("auxiliary")[0].text, "$BLOCK SET3\n");
      assert.equal(texts(tree, "preprocessor_directive").length, 5);
      assert.deepEqual(texts(tree, "comment"), []);
    } finally {
      release(tree, parser);
    }
  });

  test("keeps invalid, inline and literal BLOCK spellings out of directive syntax", () => {
    const parser = createParser();
    const invalid = [
      "$ BLOCK BEG1",
      "$BLOCK",
      "$BLOCK B",
      "$BLOCK BEG",
      "$BLOCK BEG 1",
      "$BLOCK BEGIN1",
      "$BLOCK SET1suffix",
      "$BLOCK SET1;",
      "$BLOCK SET1$comment",
      "$BLOCKER SET1",
    ];
    const source = [
      ...invalid,
      "$BLOCK SET1",
      "+SYS echo $BLOCK BEG1",
      "+PROG TEMPLATE",
      "HEAD title $BLOCK SET1",
      "LET#text '$BLOCK BEG1'",
      "<TEXT>",
      "$BLOCK SET1",
      "</TEXT>",
      "TXAB",
      "$BLOCK SET1",
      "HEAD literal legacy prose",
      "TXEN",
      "END",
    ].join("\n");
    let tree;
    try {
      tree = parser.parse(source);
      assert.equal(tree.rootNode.hasError, false, tree.rootNode.toString());
      assert.deepEqual(texts(tree, "preprocessor_keyword"), ["$BLOCK", "$BLOCK"]);
      assert.deepEqual(texts(tree, "preprocessor_name"), ["SET1", "SET1"]);
      assert.deepEqual(texts(tree, "system_command"), ["echo $BLOCK BEG1"]);
      assert.deepEqual(texts(tree, "single_quoted_string"), ["'$BLOCK BEG1'"]);
      assert.deepEqual(texts(tree, "comment"), [...invalid, "$BLOCK SET1"]);
      assert.deepEqual(texts(tree, "command_name"), ["HEAD", "TXAB", "TXEN"]);
    } finally {
      release(tree, parser);
    }
  });

  test("updates BLOCK recognition incrementally without changing table context", () => {
    const parser = createParser();
    try {
      const document = (directive) =>
        `+PROG SOFIMSHA\nNODE NO X Y Z\n1 0 0 0\n${directive}\n2 1 2 3\nEND\n`;
      let source = document("$BLOCK SET1");
      let tree = parser.parse(source);
      try {
        for (const directive of [
          "$BLOCK SET",
          "$BLOCK SET1suffix",
          "$ BLOCK SET1",
          "$BLOCK B",
          "$BLOCK END1",
          "\t$block\tBEG01 $ comment",
          "$BLOCK SET1",
        ]) {
          const after = document(directive);
          editTree(tree, source, after);
          let incremental, fresh;
          try {
            incremental = parser.parse(after, tree);
            fresh = parser.parse(after);
            assert.equal(fresh.rootNode.hasError, false, after);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), after);
            assert.equal(texts(incremental, "table_row").length, 2);
            release(tree);
            tree = incremental;
            incremental = null;
            source = after;
          } finally {
            release(incremental, fresh);
          }
        }
      } finally {
        release(tree);
      }
    } finally {
      release(parser);
    }
  });

  test("keeps complete SYS shell commands as text with preprocessor substitutions", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        const commands = [
          ["+sys", "del $(project).$d?"],
          ["SYS", "echo #VALUE ! not a comment // neither ; $$ still this line"],
          ["-SYS", 'copy "$(PROJECT).cdb" "archive #1.$d?"'],
          ["*SYS", "echo don't lose $(project).$d?"],
          ["+SYS", 'echo "unclosed $(project).$d?'],
          ["+SYS", "echo $(open"],
        ];
        const source = [
          "+PROG AQUA",
          "END",
          ...commands.map(([sigil, command]) => `${sigil} ${command}`),
          "+PROG TEMPLATE",
          "HEAD complete",
          "END",
        ].join(newline);
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.deepEqual(
            texts(tree, "system_command"),
            commands.map(([, command]) => command),
          );
          assert.deepEqual(
            texts(tree, "sys_sigil"),
            commands.map(([sigil]) => sigil),
          );
          assert.deepEqual(texts(tree, "dollar_variable"), [
            "$(project)",
            "$(PROJECT)",
            "$(project)",
            "$(project)",
          ]);
          assert.deepEqual(texts(tree, "double_quoted_string"), [
            '"$(PROJECT).cdb"',
            '"archive #1.$d?"',
          ]);
          assert.deepEqual(texts(tree, "comment"), []);
          assert.deepEqual(texts(tree, "continuation"), []);
          assert.deepEqual(texts(tree, "hash_variable"), []);
          assert.deepEqual(texts(tree, "unterminated_string"), []);
          assert.deepEqual(texts(tree, "command_name"), ["HEAD"]);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps APPLY filenames as text while retaining CADINP comments and separators", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        const source = [
          "+APPLY path#tag/$(PROJECT)_csm.dat $ contains at least one +PROG",
          'APPLY "$(NAME)_csm.dat" ! a comment',
          "-APPLY ../folder/result.dat // a comment",
          "$APPLY old.dat $$ a comment",
          "APPLY first.dat; +SYS echo done",
        ].join(newline);
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.deepEqual(
            texts(tree, "apply_argument").map((text) => text.trim()),
            [
              "path#tag/$(PROJECT)_csm.dat",
              '"$(NAME)_csm.dat"',
              "../folder/result.dat",
              "old.dat",
              "first.dat",
            ],
          );
          assert.deepEqual(texts(tree, "dollar_variable"), ["$(PROJECT)", "$(NAME)"]);
          assert.deepEqual(texts(tree, "hash_variable"), []);
          assert.deepEqual(texts(tree, "comment"), [
            "$ contains at least one +PROG",
            "! a comment",
            "// a comment",
            "$$ a comment",
          ]);
          assert.deepEqual(texts(tree, "continuation"), []);
          assert.deepEqual(texts(tree, "system_command"), ["echo done"]);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("updates SYS and APPLY text boundaries incrementally", () => {
    const parser = createParser();
    try {
      const document = (directive) =>
        `+PROG AQUA\nEND\n${directive}\n+PROG TEMPLATE\nHEAD next module\nEND`;
      let source = document("+sys del $(project).$d?");
      let tree = parser.parse(source);
      try {
        for (const directive of [
          '+SYS echo "$(project)" #VALUE ! // ; $$ literal',
          '+APPLY "$(project)_csm.dat" $ a comment',
          "*SYS echo don't lose the tail $d?",
          "+SYS echo $(open",
          "+SYS echo $(closed).$d?",
          "APPLY $(project)_csm.dat // a comment",
          "+sys del $(project).$d?",
        ]) {
          const nextSource = document(directive);
          editTree(tree, source, nextSource);
          const incremental = parser.parse(nextSource, tree);
          const fresh = parser.parse(nextSource);
          try {
            assert.equal(fresh.rootNode.hasError, false, directive);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), directive);
          } catch (error) {
            release(incremental);
            throw error;
          } finally {
            release(fresh);
          }
          release(tree);
          tree = incremental;
          source = nextSource;
        }
      } finally {
        release(tree);
      }
    } finally {
      release(parser);
    }
  });

  test("keeps SOFIMSHC ECHO EXTR values in explicit and continued records", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        const document = (value) =>
          [
            "+PROG SOFIMSHC",
            `ECHO GEOM ${value}`,
            `     ${value}`,
            `ECHO OPT GEOM VAL ${value}`,
            "END",
          ].join(newline);
        let source = document("NO");
        let tree = parser.parse(source);
        try {
          for (const value of ["EXTR", "extr", "NO", "EXTR"]) {
            const nextSource = document(value);
            editTree(tree, source, nextSource);
            const incremental = parser.parse(nextSource, tree);
            const fresh = parser.parse(nextSource);
            try {
              assert.equal(fresh.rootNode.hasError, false, nextSource);
              assert.deepEqual(texts(fresh, "invalid_command"), [], nextSource);
              assert.deepEqual(texts(fresh, "command_name"), ["ECHO", "ECHO"]);
              assert.deepEqual(texts(fresh, "item_name"), ["OPT", "VAL"]);
              assert.deepEqual(texts(fresh, "bare_value"), ["GEOM", value, value, "GEOM", value]);
              assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
            } catch (error) {
              release(incremental);
              throw error;
            } finally {
              release(fresh);
            }
            release(tree);
            tree = incremental;
            source = nextSource;
          }
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps include-fragment comments visible without an initial module", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        for (const finalNewline of ["", newline]) {
          const source =
            ["del#n2s ; sto#n2s 0 $$", "0 $$", "0 $$", "0 $$"].join(newline) + finalNewline;
          const tree = parser.parse(source);
          try {
            assert.equal(tree.rootNode.hasError, false, source);
            assert.deepEqual(texts(tree, "module_name"), []);
            assert.deepEqual(texts(tree, "command_name"), []);
            assert.deepEqual(texts(tree, "variable_keyword"), ["del", "sto"]);
            assert.deepEqual(texts(tree, "ignored_text"), []);
            const markers = tree.rootNode.descendantsOfType(["comment", "continuation"]);
            assert.deepEqual(
              markers.map((node) => node.text),
              ["$$", "$$", "$$", "$$"],
            );
            assert.deepEqual(
              markers.map((node) => node.startPosition.row),
              [0, 1, 2, 3],
            );
          } finally {
            release(tree);
          }
        }
      }
      const source =
        "plain $ comment\nplain ! comment\nplain // comment\n" +
        "plain '$$ ! // literal' $ outside\n";
      const tree = parser.parse(source);
      try {
        assert.equal(tree.rootNode.hasError, false);
        assert.deepEqual(texts(tree, "comment"), [
          "$ comment",
          "! comment",
          "// comment",
          "$ outside",
        ]);
        assert.deepEqual(texts(tree, "continuation"), []);
        assert.deepEqual(texts(tree, "string"), ["'$$ ! // literal'"]);
      } finally {
        release(tree);
      }
      for (const source of [
        "plain $(missing",
        "plain $()",
        "plain $(",
        "plain $() $ outside",
        "plain $() // outside",
        "plain $() $$",
      ]) {
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false);
          assert.deepEqual(texts(tree, "ignored_text"), [source]);
          assert.deepEqual(texts(tree, "comment"), []);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("recognizes quoted values without an initial module or trailing comment", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        for (const finalNewline of ["", newline]) {
          const lines = [
            "LC 1 TYPE \"G_1 \" CST 10 REF 'PART' SUP PERM",
            "LC 2 TYPE \"P_0 \" CST 20 REF 'PART' SUP PERM $ prestress",
            "LC 3 TYPE \"C_1 \" CST 30 REF 'PART' SUP PERM",
            '1 "number prefix"',
            "-1 'signed prefix'",
            "'$$ ! // #literal' \"literal\"",
            "\"$(name)\" '#literal'",
            "plain ''doubled single''",
            'plain ""doubled double""',
            'plain "unfinished',
          ];
          const source = lines.join(newline) + finalNewline;
          const tree = parser.parse(source);
          try {
            assert.equal(tree.rootNode.hasError, false, tree.rootNode.toString());
            for (const type of ["module_name", "command_name", "invalid_command", "ignored_text"])
              assert.deepEqual(texts(tree, type), [], source);
            assert.deepEqual(texts(tree, "double_quoted_string"), [
              '"G_1 "',
              '"P_0 "',
              '"C_1 "',
              '"number prefix"',
              '"literal"',
              '"$(name)"',
            ]);
            assert.deepEqual(texts(tree, "single_quoted_string"), [
              "'PART'",
              "'PART'",
              "'PART'",
              "'signed prefix'",
              "'$$ ! // #literal'",
              "'#literal'",
            ]);
            assert.deepEqual(texts(tree, "single_doubled_quoted_string"), ["''doubled single''"]);
            assert.deepEqual(texts(tree, "double_doubled_quoted_string"), ['""doubled double""']);
            assert.deepEqual(texts(tree, "unterminated_double_quoted_string"), ['"unfinished']);
            assert.deepEqual(texts(tree, "comment"), ["$ prestress"]);
            assert.deepEqual(texts(tree, "continuation"), []);
            assert.deepEqual(texts(tree, "hash_variable"), []);
            assert.deepEqual(texts(tree, "dollar_variable"), ["$(name)"]);
          } finally {
            release(tree);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps attached quotes in module-free bare values", () => {
    const parser = createParser();
    try {
      for (const prefix of ["It's", 'label"suffix', "-label's"]) {
        const neutral = parser.parse(`${prefix} a description`);
        const quoted = parser.parse(`${prefix} 'single' "double"`);
        try {
          assert.equal(neutral.rootNode.hasError, false);
          assert.deepEqual(texts(neutral, "ignored_text"), [`${prefix} a description`]);
          assert.equal(quoted.rootNode.hasError, false);
          assert.deepEqual(texts(quoted, "string"), ["'single'", '"double"']);
          assert.deepEqual(texts(quoted, "unterminated_string"), []);
          assert.equal(texts(quoted, "bare_value")[0], prefix);
        } finally {
          release(neutral, quoted);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("updates module-free quoted values incrementally", () => {
    const parser = createParser();
    let source = "LC 1 TYPE \"G_1 \" REF 'PART'\nLC 2 TYPE \"C_1 \" REF 'PART'\n";
    let tree = parser.parse(source);
    try {
      for (const nextSource of [
        source.replace('"G_1 "', '"G_1 " $ comment'),
        source,
        source.replaceAll('"', ""),
        source,
        source.replace('"G_1 "', '"G_1 '),
        source,
        source.slice(0, -1),
      ]) {
        editTree(tree, source, nextSource);
        const incremental = parser.parse(nextSource, tree);
        const fresh = parser.parse(nextSource);
        try {
          assert.equal(incremental.rootNode.hasError, false);
          assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
          assert.deepEqual(texts(incremental, "ignored_text"), []);
          assert.deepEqual(texts(incremental, "string"), texts(fresh, "string"));
        } finally {
          release(fresh);
        }
        release(tree);
        tree = incremental;
        source = nextSource;
      }
    } finally {
      release(tree, parser);
    }
  });

  test("updates unscoped continuation markers incrementally", () => {
    const parser = createParser();
    let source = "del#n2s ; sto#n2s 0 $$\n0 $$\n0 $$\n0 $$\n";
    let tree = parser.parse(source);
    try {
      for (const nextSource of [
        source.replace("0 $$\n0 $$", "0\n0 $$"),
        source.replaceAll("$$", "$ comment"),
        source,
        source.slice(0, -1),
        source,
      ]) {
        editTree(tree, source, nextSource);
        const incremental = parser.parse(nextSource, tree);
        const fresh = parser.parse(nextSource);
        try {
          assert.equal(incremental.rootNode.hasError, false);
          assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
          assert.deepEqual(texts(incremental, "comment"), texts(fresh, "comment"));
          assert.deepEqual(texts(incremental, "continuation"), texts(fresh, "continuation"));
        } finally {
          release(fresh);
        }
        release(tree);
        tree = incremental;
        source = nextSource;
      }
    } finally {
      release(tree, parser);
    }
  });

  test("keeps incomplete substitutions within physical quoted string boundaries", () => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        for (const literal of ["$(", "$(missing", "$()", `$(name${quote}${quote}tail`]) {
          const value = `${quote}cost ${literal}${quote}`;
          const after = `${quote}after${quote}`;
          for (const ending of ["\nEND\n", "\nEND", ""]) {
            const source = `+PROG AQUA\nHEAD ${value} outside 7 (1) ${after}${ending}`;
            const tree = parser.parse(source);
            try {
              assert.equal(tree.rootNode.hasError, false, source);
              assert.deepEqual(texts(tree, "string"), [value, after], source);
              assert.deepEqual(texts(tree, "dollar_variable"), [], source);
              assert.deepEqual(texts(tree, "bare_value"), ["outside"], source);
              assert.deepEqual(texts(tree, "number"), ["7"], source);
              assert.deepEqual(texts(tree, "parenthesized_expression"), ["(1)"], source);
              const string = tree.rootNode.descendantsOfType("string")[0];
              assert.deepEqual(string.startPosition, { row: 1, column: 5 });
              assert.deepEqual(string.endPosition, { row: 1, column: 5 + value.length });
              assert.equal(texts(tree, "unterminated_string").length, 0, source);
            } finally {
              release(tree);
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps nested substitutions whole and stops at the matching parenthesis", () => {
    const parser = createParser();
    const nested = "$(k_A_$(crck))";
    const deep = "$(prefix_$(a_$(b))_$(c))";
    const tree = parser.parse(
      `#define asetxt1 = grp2 'PP' quex ${nested}\n` +
        `SYS echo ${deep}$(next)\n` +
        `+PROG AQUA\nHEAD (${nested})\n<TEXT>\n${deep}\n</TEXT>\nEND\n`,
    );
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "dollar_variable"), [nested, deep, "$(next)", nested, deep]);
      assert.deepEqual(texts(tree, "parenthesized_expression"), [`(${nested})`]);
    } finally {
      release(tree, parser);
    }
  });

  test("parses formatted arithmetic in quoted labels and explanatory text", () => {
    const parser = createParser();
    const tree = parser.parse(
      "+PROG SOFIMSHA\nrset 'C#(#i+1)'\n" +
        'HEAD "A #plain #(R1,9.1)#(SQR(#a(#i+2)*1.5E-3), 8.3) $(unit)"\n' +
        "TXB #(#2,6.0)\n<TEXT>\n#((#x+4)/2,0.0)\n</TEXT>\nEND\n",
    );
    try {
      assert.equal(tree.rootNode.hasError, false, tree.rootNode.toString());
      assert.deepEqual(texts(tree, "formatted_value"), [
        "#(#i+1)",
        "#(R1,9.1)",
        "#(SQR(#a(#i+2)*1.5E-3), 8.3)",
        "#(#2,6.0)",
        "#((#x+4)/2,0.0)",
      ]);
      assert.deepEqual(texts(tree, "hash_variable_name"), ["#i", "#a", "#i", "#2", "#x"]);
      assert.deepEqual(texts(tree, "hash_arguments"), ["(#i+2)"]);
      assert.deepEqual(texts(tree, "dollar_variable"), ["$(unit)"]);
    } finally {
      release(tree, parser);
    }
  });

  test("keeps literal and unfinished hash text within its quotes", () => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        const label = `${quote}#plain #() #(  ) #(cost $10!) #(#) #(#i+1${quote}`;
        const tree = parser.parse(`+PROG AQUA\nHEAD ${label} outside (2)\nEND\n`);
        try {
          assert.equal(tree.rootNode.hasError, false);
          assert.deepEqual(texts(tree, "string"), [label]);
          assert.deepEqual(texts(tree, "formatted_value"), []);
          assert.deepEqual(texts(tree, "hash_variable_name"), []);
          assert.deepEqual(texts(tree, "bare_value"), ["outside"]);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("preserves quoted substitutions and doubled escapes in both quote styles", () => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        const other = quote === "'" ? '"' : "'";
        for (const substitution of [
          "$(NAME)",
          "$(k_A_$(crck))",
          `$(name${quote}${quote}tail)`,
          `$(name${other}tail)`,
        ]) {
          const value = `${quote}prefix ${quote}${quote}quoted${quote}${quote} ${substitution}${quote}`;
          const tree = parser.parse(`+PROG AQUA\nHEAD ${value} outside\nEND\n`);
          try {
            assert.equal(tree.rootNode.hasError, false, value);
            assert.deepEqual(texts(tree, "string"), [value], value);
            assert.deepEqual(texts(tree, "dollar_variable"), [substitution], value);
            assert.deepEqual(texts(tree, "bare_value"), ["outside"], value);
          } finally {
            release(tree);
          }
        }
        const incomplete = `${quote}prefix ${quote}${quote}quoted${quote}${quote} $(missing${quote}`;
        const tree = parser.parse(`+PROG AQUA\nHEAD ${incomplete} outside\nEND\n`);
        try {
          assert.equal(tree.rootNode.hasError, false);
          assert.deepEqual(texts(tree, "string"), [incomplete]);
          assert.deepEqual(texts(tree, "bare_value"), ["outside"]);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("preserves incomplete quoted substitutions inside other record surfaces", () => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        const value = `${quote}cost $(missing${quote}`;
        for (const source of [
          `+PROG AQUA\nHEAD (1 ${value}) outside\nEND\n`,
          `+PROG AQUA\n<TEXT,TITLE=${value}>\nbody\n</TEXT>\nEND\n`,
          `#define message = ${value} outside\n`,
        ]) {
          const tree = parser.parse(source);
          try {
            assert.equal(tree.rootNode.hasError, false, source);
            assert.deepEqual(texts(tree, "string"), [value], source);
            assert.deepEqual(texts(tree, "dollar_variable"), [], source);
          } finally {
            release(tree);
          }
        }
        const unterminated = parser.parse(`+PROG AQUA\nHEAD ${quote}cost $(missing\nEND\n`);
        try {
          assert.equal(unterminated.rootNode.hasError, false);
          assert.equal(texts(unterminated, "unterminated_string").length, 1);
        } finally {
          release(unterminated);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("matches quoted substitution boundaries after incremental delimiter and argument edits", () => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        const before = `+PROG AQUA\nHEAD ${quote}prefix $(NAME)${quote} outside (1)\nEND\n`;
        const alternatives = [
          before.replace("$(NAME)", "#(#i+1)"),
          before.replace("$(NAME)", "#(#a(#i),8.2"),
          before.replace("$(NAME)", "$(NAME"),
          before.replace("$(NAME)", "$("),
          before.replace("$(NAME)", `$(NAME${quote}${quote}tail)`),
          before.replace("$(NAME)", `$(NAME${quote}${quote}tail`),
          before.replace("$(NAME)", "$(NAME").replace("(1)", "(2)"),
          before.replace("outside (1)", `${quote}next $(PARTIAL${quote} (2)`),
        ];
        for (const changed of alternatives) {
          for (const [original, updated] of [
            [before, changed],
            [changed, before],
          ]) {
            const old = parser.parse(original);
            let incremental, fresh;
            try {
              editTree(old, original, updated);
              incremental = parser.parse(updated, old);
              fresh = parser.parse(updated);
              assert.equal(fresh.rootNode.hasError, false, updated);
              assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), updated);
            } finally {
              release(old, incremental, fresh);
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("bounds lexical work for repeated incomplete substitutions inside quoted strings", (t) => {
    const parser = createParser();
    try {
      for (const quote of ["'", '"']) {
        for (const count of [128, 512]) {
          const value = `${quote}${"$( ".repeat(count)}${quote}`;
          const source = `+PROG AQUA\nHEAD ${value} outside (1)\nEND\n`;
          let consumed = 0;
          parser.setLogger((message) => {
            if (isLog(message, "consume")) consumed++;
          });
          let tree;
          try {
            tree = parser.parse(source);
            assert.equal(tree.rootNode.hasError, false);
          } finally {
            parser.setLogger(null);
          }
          try {
            assert.deepEqual(texts(tree, "string"), [value]);
            assert.deepEqual(texts(tree, "dollar_variable"), []);
            assert.deepEqual(texts(tree, "bare_value"), ["outside"]);
            assert.ok(
              consumed < source.length * 8,
              `${consumed} lexer advances for ${source.length} characters`,
            );
            t.diagnostic(
              `${quote} ${count} incomplete substitutions: ${consumed} lexer advances/${source.length} characters`,
            );
          } finally {
            release(tree);
          }
        }
      }
    } finally {
      parser.setLogger(null);
      release(parser);
    }
  });

  test("separates schema DEL commands from attached variable deletions", () => {
    const parser = createParser();
    try {
      for (const command of ["QUAD", "NODE"]) {
        for (const prefix of ["", "END\n"]) {
          const source = `+PROG SOFIMSHA\n${prefix}${command} NO 1\nDEL QUAD 1 2 GRP\nDEL#temporary\n${command} NO 2\nEND\n`;
          const tree = parser.parse(source);
          try {
            assert.equal(tree.rootNode.hasError, false, source);
            assert.deepEqual(texts(tree, "command_name"), [command, "DEL", command]);
            assert.deepEqual(texts(tree, "variable_keyword"), ["DEL"]);
            assert.deepEqual(texts(tree, "hash_variable_name"), ["#temporary"]);
          } finally {
            release(tree);
          }
          const updated = source.replace("DEL QUAD 1 2 GRP", "DEL BRIC 11 13 GRP");
          for (const [before, after] of [
            [source, updated],
            [updated, source],
          ]) {
            const original = parser.parse(before);
            let incremental, fresh;
            try {
              editTree(original, before, after);
              incremental = parser.parse(after, original);
              fresh = parser.parse(after);
              assert.equal(fresh.rootNode.hasError, false, after);
              assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
            } finally {
              release(original, incremental, fresh);
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps empty inline DEFINE values on their own lines", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        for (const finalNewline of ["", newline]) {
          for (const [opening, closing] of [
            [[], []],
            [["+PROG TEMPLATE"], ["END"]],
            [["+PROG TEMPLATE", "END"], []],
          ]) {
            for (const comment of ["", " ! empty", " $ empty", " // empty"]) {
              const definitions = [`#define asetxt1 =${comment}`, "#define asetxt2 ="];
              const source =
                [...opening, ...definitions, "LET#next 1", ...closing].join(newline) + finalNewline;
              const tree = parser.parse(source);
              try {
                assert.equal(tree.rootNode.hasError, false, source);
                assert.deepEqual(
                  texts(tree, "preprocessor_keyword"),
                  ["#define", "#define"],
                  source,
                );
                assert.deepEqual(texts(tree, "preprocessor_name"), ["asetxt1", "asetxt2"], source);
                assert.deepEqual(texts(tree, "preprocessor_value"), ["=", "="], source);
                assert.deepEqual(texts(tree, "preprocessor_define_header"), [], source);
                assert.deepEqual(texts(tree, "ignored_text"), [], source);
                assert.deepEqual(texts(tree, "variable_keyword"), ["LET"], source);
                assert.deepEqual(texts(tree, "hash_variable_name"), ["#next"], source);
                assert.deepEqual(texts(tree, "comment"), comment ? [comment.trim()] : [], source);
                assert.deepEqual(
                  texts(tree, "preprocessor_define_statement"),
                  definitions.map((definition) => definition + newline),
                  source,
                );
                for (const value of tree.rootNode.descendantsOfType("preprocessor_value")) {
                  assert.equal(value.endPosition.row, value.startPosition.row, source);
                }
              } finally {
                release(tree);
              }
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps TEMPLATE command validation active after empty inline DEFINE values", () => {
    const parser = createParser();
    try {
      for (const comment of ["", " ! empty", " $ empty", " // empty"]) {
        const source = `+PROG TEMPLATE\n#define asetxt1 =${comment}\n#define asetxt2 =\nDSLC 1\nEND\n`;
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.deepEqual(texts(tree, "preprocessor_value"), ["=", "="], source);
          assert.deepEqual(texts(tree, "preprocessor_define_header"), [], source);
          assert.deepEqual(texts(tree, "invalid_command"), ["DSLC"], source);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("preserves following statements after removing and restoring an inline DEFINE value", () => {
    const parser = createParser();
    try {
      for (const newline of ["\n", "\r\n"]) {
        for (const [opening, closing] of [
          [[], []],
          [["+PROG TEMPLATE"], ["END"]],
          [["+PROG TEMPLATE", "END"], []],
        ]) {
          const before = [
            ...opening,
            "#define asetxt1 = initial",
            "#define asetxt2 =",
            "LET#next 1",
            ...closing,
          ].join(newline);
          const empty = before.replace("= initial", "=");
          for (const [original, updated] of [
            [before, empty],
            [empty, before],
          ]) {
            const tree = parser.parse(original);
            let incremental, fresh;
            try {
              editTree(tree, original, updated);
              incremental = parser.parse(updated, tree);
              fresh = parser.parse(updated);
              assert.equal(fresh.rootNode.hasError, false, updated);
              assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), updated);
              assert.deepEqual(
                texts(incremental, "preprocessor_name"),
                ["asetxt1", "asetxt2"],
                updated,
              );
              assert.deepEqual(
                texts(incremental, "preprocessor_value"),
                [updated === empty ? "=" : "= initial", "="],
                updated,
              );
              assert.deepEqual(texts(incremental, "variable_keyword"), ["LET"], updated);
            } finally {
              release(tree, incremental, fresh);
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("ends tables before scalar and block DEFINE headers without losing their module", () => {
    const parser = createParser();
    try {
      for (const prefix of ["", "END\n"]) {
        const before = `+PROG SOFIMSHA\n${prefix}NODE NO X Y Z\n1 0 0 0\n#define scale=1\n#define nodes\nNODE 2 X $(scale)\n#enddef\nEND\n`;
        const updated = before.replace("#define scale=1", "#define scale=2 ! changed");
        for (const source of [before, updated]) {
          const tree = parser.parse(source);
          try {
            assert.equal(tree.rootNode.hasError, false, source);
            assert.deepEqual(texts(tree, "command_name"), ["NODE", "NODE"]);
            assert.equal(texts(tree, "table_definition").length, 1);
            assert.equal(texts(tree, "table_row").length, 1);
            assert.equal(texts(tree, "preprocessor_define_statement").length, 1);
            assert.equal(texts(tree, "preprocessor_define_header").length, 1);
            assert.deepEqual(texts(tree, "preprocessor_name"), ["scale", "nodes"]);
            assert.deepEqual(texts(tree, "ignored_text"), []);
          } finally {
            release(tree);
          }
        }
        for (const [original, after] of [
          [before, updated],
          [updated, before],
        ]) {
          const tree = parser.parse(original);
          let incremental, fresh;
          try {
            editTree(tree, original, after);
            incremental = parser.parse(after, tree);
            fresh = parser.parse(after);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
          } finally {
            release(tree, incremental, fresh);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("ends tables before attached and separated variable statements", () => {
    const parser = createParser();
    try {
      for (const keyword of ["STO", "LET", "RCL", "DEL", "DBG", "PRT"]) {
        for (const spelling of [
          keyword,
          keyword.toLowerCase(),
          keyword[0] + keyword.slice(1).toLowerCase(),
        ]) {
          for (const spacing of ["", " ", "\t"]) {
            const statement = `${spelling}${spacing}#value 0.21 ! setup`;
            const before = `+PROG SOFILOAD\nACT TYPE PART SUP GAMU\nlp_u q_1 cond 1.35\n${statement}\nACT TYPE PART SUP GAMU\nlp_x q_1 unsi 1.35\nLC 1\nEND\n`;
            const after = before.replace("#value 0.21", "#other -1.175");
            for (const source of [before, after]) {
              const tree = parser.parse(source);
              try {
                assert.equal(tree.rootNode.hasError, false, source);
                assert.deepEqual(texts(tree, "variable_keyword"), [spelling], source);
                assert.equal(texts(tree, "variable_statement").length, 1, source);
                assert.equal(texts(tree, "table_row").length, 2, source);
                assert.deepEqual(texts(tree, "command_name"), ["ACT", "ACT", "LC"], source);
                assert.equal(texts(tree, "table_definition").length, 2, source);
                const variable = tree.rootNode.descendantsOfType("variable_statement")[0];
                assert.equal(variable.parent.parent.type, "input_block", source);
              } finally {
                release(tree);
              }
            }
            const original = parser.parse(before);
            let incremental, fresh;
            try {
              editTree(original, before, after);
              incremental = parser.parse(after, original);
              fresh = parser.parse(after);
              assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), statement);
            } finally {
              release(original, incremental, fresh);
            }
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("inserting and removing a variable statement invalidates the following table rows", () => {
    const parser = createParser();
    const before = "+PROG SOFILOAD\nACT TYPE PART SUP\nlp_u q_1 cond\nlp_x q_1 unsi\nLC 1\nEND\n";
    const after = before.replace("lp_x", "STO #value 1\nlp_x");
    try {
      for (const [original, updated, rows] of [
        [before, after, 1],
        [after, before, 2],
      ]) {
        const tree = parser.parse(original);
        let incremental, fresh;
        try {
          editTree(tree, original, updated);
          incremental = parser.parse(updated, tree);
          fresh = parser.parse(updated);
          assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode));
          assert.equal(texts(fresh, "table_row").length, rows);
          assert.deepEqual(texts(fresh, "ERROR"), rows === 1 ? ["lp_x q_1 unsi"] : []);
          assert.deepEqual(texts(fresh, "command_name"), ["ACT", "LC"]);
          for (const variable of fresh.rootNode.descendantsOfType("variable_statement")) {
            assert.equal(variable.parent.parent.type, "input_block");
          }
        } finally {
          release(tree, incremental, fresh);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps variable-like table cells as data around structured statements", () => {
    const parser = createParser();
    try {
      for (const boundary of [
        "LOOP#i 2\nENDLOOP",
        "IF 1\nENDIF",
        "#DEFINE value=1",
        "#INCLUDE model",
        "#UNDEF model",
        "@KEY 1",
        "LC 1",
      ]) {
        const source = `+PROG SOFILOAD\nACT TYPE PART SUP GAMU\nSTO q_1 cond 1.35\nLET q_1 unsi 1.35\nsto 'title' cond 1.35\n${boundary}\nEND\n`;
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.equal(texts(tree, "table_row").length, 3, source);
          assert.deepEqual(texts(tree, "variable_statement"), [], source);
          assert.ok(texts(tree, "bare_value").includes("STO"), source);
          assert.ok(texts(tree, "bare_value").includes("LET"), source);
          assert.ok(texts(tree, "bare_value").includes("sto"), source);
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps INCLUDE and UNDEF transparent between table rows", () => {
    const parser = createParser();
    const source =
      "+PROG SOFILOAD\nACT TYPE PART SUP\nlp_u q_1 cond\n#INCLUDE extra\n#UNDEF extra\nlp_x q_1 unsi\nEND\n";
    const tree = parser.parse(source);
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.equal(texts(tree, "table_row").length, 2);
      assert.deepEqual(texts(tree, "preprocessor_keyword"), ["#INCLUDE", "#UNDEF"]);
      assert.deepEqual(texts(tree, "command_name"), ["ACT"]);
    } finally {
      release(tree, parser);
    }
  });

  test("only a standalone variable statement ends a table", () => {
    const parser = createParser();
    const source =
      "+PROG SOFILOAD\nACT TYPE PART SUP\nlp_u STO #value\nLET #! no variable argument\nlp_x q_1 unsi\nEND\n";
    const tree = parser.parse(source);
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.equal(texts(tree, "table_row").length, 3);
      assert.deepEqual(texts(tree, "variable_keyword"), []);
      assert.deepEqual(texts(tree, "hash_variable_name"), ["#value"]);
    } finally {
      release(tree, parser);
    }
  });

  test("preserves ordinary Unicode characters instead of stripping partial BOMs", () => {
    const parser = createParser();
    const words = ["ïABC", "»ABC", "¿ABC", "ï»,", "ïPROG", "»PROG", "¿PROG", "µ+PROG"];
    const source = `+PROG AQUA\nHEAD ${words.join(" ")}\nEND\n`;
    const tree = parser.parse(source);
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "bare_value"), words);
      assert.equal(tree.rootNode.descendantsOfType("program").length, 1);
      for (const marker of ["ï", "»", "¿"]) {
        const invalid = parser.parse(`+PROG ${marker}AQUA\nCONC NO 1\nEND\n`);
        try {
          assert.deepEqual(texts(invalid, "module_name"), [], marker);
          assert.ok(invalid.rootNode.hasError || texts(invalid, "invalid_module").length, marker);
        } finally {
          release(invalid);
        }
      }
    } finally {
      release(tree, parser);
    }
  });

  test("accepts complete BOMs while preserving them inside strings and TEXT", () => {
    const parser = createParser();
    try {
      for (const bom of ["\uFEFF", "ï»¿"]) {
        const tree = parser.parse(`+PROG AQUA\nHEAD A;${bom}PROG ASE\nEND\n`);
        try {
          assert.equal(tree.rootNode.hasError, false, bom);
          assert.deepEqual(texts(tree, "module_name"), ["AQUA", "ASE"], bom);
          assert.equal(texts(tree, "unterminated_input_block").length, 1, bom);
        } finally {
          release(tree);
        }
        const treeWithText = parser.parse(`+PROG AQUA\nHEAD '${bom}'\n<TEXT>${bom}</TEXT>\nEND\n`);
        try {
          assert.equal(treeWithText.rootNode.hasError, false);
          assert.deepEqual(texts(treeWithText, "string"), [`'${bom}'`]);
          assert.deepEqual(texts(treeWithText, "text_content"), [bom]);
        } finally {
          release(treeWithText);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("keeps failed TEXT substitutions literal without hiding other variables or later lines", () => {
    const parser = createParser();
    const tree = parser.parse(
      "+PROG AQUA\n<TEXT>\n$( first $( #A $( #B\n$(VALID) #C\r\n$() $(NEXT)\n</TEXT>\nEND\n",
    );
    try {
      assert.equal(tree.rootNode.hasError, false);
      assert.deepEqual(texts(tree, "hash_variable_name"), ["#A", "#B", "#C"]);
      assert.deepEqual(texts(tree, "dollar_variable"), ["$(VALID)", "$(NEXT)"]);
      assert.equal(texts(tree, "text_fragment").filter((text) => text === "$").length, 4);
    } finally {
      release(tree, parser);
    }
  });

  test("invalidates failed TEXT lookahead after delimiter and line-boundary edits", () => {
    const parser = createParser();
    const before = "+PROG AQUA\n<TEXT>\n$( first $( #A\n$(VALID) #B\n</TEXT>\nEND\n";
    const alternatives = [
      before.replace("#A", "#A)"),
      before.replace("#A\n", "#A)\n"),
      before.replace("$( first $(", "$( first\n$("),
      before.replace("#A\n", "#A "),
      before.replace("$( first", "literal"),
      before.replace("$(VALID)", "$(VALID"),
      before.replace("\n$(VALID)", "\r\n$(VALID)"),
    ];
    try {
      for (const after of alternatives) {
        for (const [original, updated] of [
          [before, after],
          [after, before],
        ]) {
          const tree = parser.parse(original);
          let incremental, fresh;
          try {
            editTree(tree, original, updated);
            incremental = parser.parse(updated, tree);
            fresh = parser.parse(updated);
            assert.equal(fresh.rootNode.hasError, false, updated);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), updated);
          } finally {
            release(tree, incremental, fresh);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("bounds TEXT lexical work by input length for repeated failed substitutions", (t) => {
    const parser = createParser();
    try {
      for (const count of [128, 512]) {
        const source = `+PROG AQUA\n<TEXT>\n${"$( ".repeat(count)}\n</TEXT>\nEND\n`;
        let consumed = 0;
        parser.setLogger((message) => {
          if (isLog(message, "consume")) consumed++;
        });
        let tree;
        try {
          tree = parser.parse(source);
          assert.equal(tree.rootNode.hasError, false);
        } finally {
          parser.setLogger(null);
          release(tree);
        }
        assert.ok(
          consumed < source.length * 8,
          `${consumed} lexer advances for ${source.length} characters`,
        );
        t.diagnostic(
          `${count} failed substitutions: ${consumed} lexer advances/${source.length} characters`,
        );
      }
    } finally {
      parser.setLogger(null);
      release(parser);
    }
  });

  test("keeps command boundaries transparent to prose, legacy text, and auxiliary statements", () => {
    const parser = createParser();
    const cases = [
      [
        "+PROG TEMPLATE\nHEAD @NAME ; selector KWL not necessary\nUNKNOWN next line\nEND\n",
        ["HEAD"],
        ["UNKNOWN"],
      ],
      [
        "+PROG SOFIMSHA\nTXAB title\nNODE IF LOOP HEAD unknown\nTXEN\nPAGE UNII 0\nEND\n",
        ["TXAB", "TXEN", "PAGE"],
        [],
      ],
      [
        "+PROG SOFIMSHA\nEND\nNODE 1 X 0\nLET#A 1\n#include file.inc\n#define a = 1\nX 2\nIF #A\nNODE 2 X 3\nENDIF\nEND\n",
        ["NODE", "NODE"],
        [],
      ],
      [
        "+PROG AQUA\nHEAD 'text'\n  <TEXT,FILE=+#outfile,TITLE='title'>\n#body $(value)\n<\\TEXT>\nEND\n",
        ["HEAD"],
        [],
      ],
    ];
    try {
      for (const [source, commands, invalid] of cases) {
        const tree = parser.parse(source);
        try {
          assert.equal(tree.rootNode.hasError, false, source);
          assert.deepEqual(texts(tree, "command_name"), commands, source);
          assert.deepEqual(texts(tree, "invalid_command"), invalid, source);
          if (source.includes("<TEXT,")) {
            assert.equal(texts(tree, "text_block").length, 1);
            assert.deepEqual(texts(tree, "hash_variable_name"), ["#outfile", "#body"]);
          }
          if (source.includes("#include")) {
            const command = tree.rootNode.descendantsOfType("command")[0];
            assert.deepEqual(
              command.childrenForFieldName("auxiliary").map((node) => node.type),
              ["variable_statement", "preprocessor_directive", "preprocessor_define_statement"],
            );
            assert.equal(command.childrenForFieldName("record").length, 2);
          }
        } finally {
          release(tree);
        }
      }
    } finally {
      release(parser);
    }
  });

  test("matches fresh command boundaries after inserting and deleting following statements", () => {
    const parser = createParser();
    const before = "+PROG SOFIMSHA\nEND\nNODE 1 X 0\nNODE 2 X 1\nEND\n";
    const alternatives = [
      before.replace("NODE 2 X 1", "X 1"),
      before.replace("NODE 2 X 1", "IF #A\nNODE 2 X 1\nENDIF"),
      before.replace("NODE 2 X 1", "<PICT>\nNODE 2 X 1\n</PICT>"),
      before.replace("NODE 2 X 1", "<TEXT,TITLE='note'>\n#A $(B)\n</TEXT>"),
      before.replace("NODE 2 X 1", "@KEY 1 2"),
      before.replace("NODE 2 X 1", "@ note"),
      before.replace("NODE 2 X 1", "#IF $(A)\nNODE 2 X 1\n#ENDIF"),
      before.replace("NODE 2 X 1", "+PROG SOFIMSHA\nNODE 2 X 1"),
      before.replace("NODE 2 X 1", "$PROG SOFIMSHA\nNODE 2 X 1"),
      before.replace("NODE 2 X 1", "+APPLY file.inc"),
    ];
    try {
      for (const alternative of alternatives) {
        for (const [original, updated] of [
          [before, alternative],
          [alternative, before],
        ]) {
          const tree = parser.parse(original);
          let incremental, fresh;
          try {
            editTree(tree, original, updated);
            incremental = parser.parse(updated, tree);
            fresh = parser.parse(updated);
            assert.equal(fresh.rootNode.hasError, false, updated);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), updated);
          } finally {
            release(tree, incremental, fresh);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("recognizes table headers once while preserving row fields and ordinary records", () => {
    const parser = createParser();
    try {
      for (const suffix of ["", " ! note", " $ note", " // note", "\uFEFF", " ï»¿"]) {
        const tree = parser.parse(
          `+PROG SOFIMSHA\nNODE NO X Y Z${suffix}\n1 2 3 4\n2 3 4 5\nEND\n`,
        );
        try {
          assert.equal(tree.rootNode.hasError, false, suffix);
          const command = tree.rootNode.descendantsOfType("command")[0];
          assert.equal(command.childForFieldName("record").type, "table_definition", suffix);
          const group = command.descendantsOfType("table_body_group")[0];
          assert.deepEqual(
            group.childrenForFieldName("record").map((node) => node.type),
            ["table_row", "table_row"],
            suffix,
          );
          assert.deepEqual(texts(tree, "item_name"), ["NO", "X", "Y", "Z"], suffix);
        } finally {
          release(tree);
        }
      }
      const table = "+PROG SOFIMSHA\nNODE NO X Y Z\n1 2 3 4\nEND\n";
      for (const changed of [
        table.replace("NO X", "NO 1 X"),
        table.replace("X Y", "X unknown Y"),
        table.replace("X Y", "X $(A) Y"),
        table.replace("X Y", "X #A Y"),
      ]) {
        for (const [before, after] of [
          [table, changed],
          [changed, table],
        ]) {
          const tree = parser.parse(before);
          let incremental, fresh;
          try {
            editTree(tree, before, after);
            incremental = parser.parse(after, tree);
            fresh = parser.parse(after);
            assert.equal(fresh.rootNode.hasError, false, after);
            assert.deepEqual(snapshot(incremental.rootNode), snapshot(fresh.rootNode), after);
          } finally {
            release(tree, incremental, fresh);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  test("preserves cells and statement boundaries after indented table rows", () => {
    const parser = createParser();
    const source = [
      "+PROG SOFILOAD",
      "ACT TYPE PART SUP",
      "\t 'lp_u' q_1 COND ; 'lp_v' q_2 PERM",
      " \t$BLOCK SET2",
      " \t! comment",
      " \t#include file.dat",
      " \tlp_x q_1 COND",
      " \tSTO#next 2",
      "  LC 1",
      " END",
      "",
    ].join("\n");
    let tree, switchedProgram;
    try {
      tree = parser.parse(source);
      assert.equal(tree.rootNode.hasError, false);
      const group = tree.rootNode.descendantsOfType("table_body_group")[0];
      const rows = group.childrenForFieldName("record");
      assert.deepEqual(
        rows.map((row) => row.childrenForFieldName("value").map((value) => value.text)),
        [
          ["'lp_u'", "q_1", "COND"],
          ["'lp_v'", "q_2", "PERM"],
          ["lp_x", "q_1", "COND"],
        ],
      );
      assert.deepEqual(
        rows.map((row) => row.startPosition.column),
        [0, 20, 0],
      );
      assert.deepEqual(
        rows.map((row) => row.childForFieldName("value").startPosition.column),
        [2, 20, 2],
      );
      assert.deepEqual(
        group.childrenForFieldName("auxiliary").map((node) => node.text),
        ["$BLOCK SET2\n", "#include file.dat\n"],
      );
      assert.deepEqual(texts(tree, "comment"), ["! comment"]);
      assert.deepEqual(texts(tree, "variable_statement"), ["STO#next 2\n"]);
      assert.deepEqual(texts(tree, "command_name"), ["ACT", "LC"]);
      assert.deepEqual(texts(tree, "control_keyword"), ["END"]);

      switchedProgram = parser.parse(
        "+PROG SOFIMSHA\nNODE NO X Y Z\n  1 0 0 0\n  +PROG AQUA\nEND\n",
      );
      assert.equal(switchedProgram.rootNode.hasError, false);
      assert.deepEqual(texts(switchedProgram, "module_name"), ["SOFIMSHA", "AQUA"]);
      assert.equal(texts(switchedProgram, "table_row").length, 1);
      assert.equal(texts(switchedProgram, "unterminated_input_block").length, 1);
    } finally {
      release(tree, switchedProgram, parser);
    }
  });

  for (const fixture of [
    {
      name: "SOFIMSHA table",
      module: "SOFIMSHA",
      header: "NODE NO X Y Z",
      nextCommand: "NODE 900 X 1",
      row: (index) => ` ${index + 1} 0 0 0\n`,
      changedRow: (index) => ` ${index + 1} A 0 0\n`,
    },
    {
      name: "MAXIMA table",
      module: "MAXIMA",
      header: "SUPP ETYP TYPE LC",
      nextCommand: "SUPP ETYP NODE TYPE N LC 501",
      row: (index) => `\t'BEAM' MY ${index + 501}\n`,
      changedRow: (index) => `\tBEAM MY ${index + 501}\n`,
    },
  ]) {
    test(`keeps ${fixture.name} row fields and local changed ranges across group boundary edits`, () => {
      const parser = createParser();
      const tableRows = Array.from({ length: 256 }, (_, index) => fixture.row(index));
      const prefix = `+PROG ${fixture.module}\n${fixture.header}\n`;
      const source = prefix + tableRows.join("") + `${fixture.nextCommand}\nEND\n`;
      const snapshotWithoutGroups = (node) => {
        const children = node.children.flatMap(snapshotWithoutGroups);
        return node.type === "table_body_group"
          ? children
          : [[node.type, node.startIndex, node.endIndex, children]];
      };
      let baseline;
      try {
        baseline = parser.parse(source);
        assert.equal(baseline.rootNode.hasError, false);
        const commands = baseline.rootNode
          .descendantsOfType("command_name")
          .map((node) => node.text);
        const command = baseline.rootNode.descendantsOfType("command")[0];
        assert.equal(command.childForFieldName("record").type, "table_definition");
        const groups = command.descendantsOfType("table_body_group");
        const groupedRows = groups.map((group) => group.childrenForFieldName("record"));
        assert.deepEqual(
          groupedRows.map((rows) => rows.length),
          [64, 64, 64, 64],
        );
        for (const row of groupedRows.flat()) {
          assert.equal(row.type, "table_row");
          assert.equal(row.startPosition.column, 0);
          assert.equal(row.childForFieldName("value").startPosition.column, 1);
        }
        assert.equal(commands.length, 2);
        for (const row of [63, 64, 65, 127, 128, 129]) {
          const start = prefix.length + tableRows.slice(0, row).join("").length;
          const end = start + tableRows[row].length;
          for (const [startIndex, oldEndIndex, inserted, expectedRowCount] of [
            [start, end, fixture.changedRow(row), tableRows.length],
            [start, start + 1, "  ", tableRows.length],
            [start, start, fixture.row(999), tableRows.length + 1],
            [start, end, "", tableRows.length - 1],
            [start, start, "\n", tableRows.length],
            [start + 1, start + 1, "\n", tableRows.length],
            [end - 1, end - 1, "\n", tableRows.length],
          ]) {
            const updated = source.slice(0, startIndex) + inserted + source.slice(oldEndIndex);
            const newEndIndex = startIndex + inserted.length;
            const old = parser.parse(source);
            let incremental, fresh;
            try {
              const startPosition = pointAt(source, startIndex);
              old.edit({
                startIndex,
                oldEndIndex,
                newEndIndex,
                startPosition,
                oldEndPosition: pointAt(source, oldEndIndex),
                newEndPosition: pointAt(updated, newEndIndex),
              });
              incremental = parser.parse(updated, old);
              fresh = parser.parse(updated);
              assert.equal(incremental.rootNode.hasError, false);
              assert.equal(fresh.rootNode.hasError, false);
              assert.deepEqual(
                snapshotWithoutGroups(incremental.rootNode),
                snapshotWithoutGroups(fresh.rootNode),
              );
              assert.equal(texts(incremental, "table_row").length, expectedRowCount);
              assert.deepEqual(texts(incremental, "command_name"), commands);
              for (const range of old.getChangedRanges(incremental)) {
                assert.ok(range.startPosition.row >= startPosition.row - 1);
                assert.ok(range.endPosition.row <= startPosition.row + 64);
              }
            } finally {
              release(old, incremental, fresh);
            }
          }
        }
      } finally {
        release(baseline, parser);
      }
    });
  }

  test("bounds initial tree construction for numeric table rows", (t) => {
    const parser = createParser();
    const count = 128;
    const source =
      "+PROG SOFIMSHC\nSPT NO X Y Z\n" +
      "  510001   12.35   0.000  -156.[mm]\n".repeat(count) +
      "END\n";
    let tree;
    let reductions = 0;
    try {
      // Include hidden grammar nodes. Their cost is invisible in a named tree dump.
      parser.setLogger((message) => {
        if (isLog(message, "reduce")) reductions++;
      });
      tree = parser.parse(source);
      parser.setLogger(null);
      assert.equal(tree.rootNode.hasError, false);
      const rows = tree.rootNode.descendantsOfType("table_row");
      assert.equal(rows.length, count);
      assert.deepEqual(
        rows[0].childrenForFieldName("value").map((n) => n.text),
        ["510001", "12.35", "0.000", "-156.", "[mm]"],
      );
      assert.equal(rows[0].startPosition.column, 0);
      assert.equal(rows[0].childForFieldName("value").startPosition.column, 2);
      assert.ok(reductions > 0 && reductions < count * 4, String(reductions));
      t.diagnostic(reductions + " reductions for " + count + " rows");
    } finally {
      parser.setLogger(null);
      release(tree, parser);
    }
  });

  test("keeps every value across short, wide and comma-separated table rows", () => {
    const parser = createParser();
    const prefix = "+PROG SOFIMSHC\nSPT NO X Y Z\n";
    try {
      for (const width of [1, 2, 7, 8, 9, 17, 64]) {
        const values = Array.from({ length: width }, (_, i) => String(i + 1));
        for (const separator of [" ", " , "]) {
          const row = "\t" + values.join(separator) + "\r\n";
          const tree = parser.parse(prefix + row + "END\n");
          try {
            assert.equal(tree.rootNode.hasError, false, row);
            const record = tree.rootNode.descendantsOfType("table_row")[0];
            assert.equal(record.text, row);
            const cells = record.childrenForFieldName("value");
            assert.deepEqual(
              cells.map((n) => n.text),
              values,
            );
            assert.equal(cells.at(-1).endIndex, prefix.length + row.length - 2);
          } finally {
            release(tree);
          }
        }
      }
    } finally {
      release(parser);
    }
  });

  const shapes = {
    program: ["", ""],
    "module tail": ["END\n", ""],
    LOOP: ["LOOP #I 10\n", "ENDLOOP\n"],
    IF: ["IF #I\n", "ENDIF\n"],
    ELSEIF: ["IF #I\nHEAD first\nELSEIF 1\n", "ENDIF\n"],
    ELSE: ["IF #I\nHEAD first\nELSE\n", "ENDIF\n"],
    PICT: ["<PICT>\n", "</PICT>\n"],
    table: ["NODE NO X Y Z\n", ""],
    "implicit records": ["NODE 1 X 0 Y 0 Z 0\n", ""],
  };
  for (const [shape, [opening, closing]] of Object.entries(shapes)) {
    test(`reuses ${shape} rows when editing its last record`, (t) => {
      const parser = createParser();
      const count = 4096;
      const table = shape === "table";
      const implicit = shape === "implicit records";
      const rows = Array.from({ length: count }, (_, index) =>
        table || implicit ? `${index + 1} ${index} 0 0` : `NODE ${index + 1} X ${index} Y 0 Z 0`,
      );
      const before = `+PROG SOFIMSHA\n${opening}${rows.join("\n")}\n${closing}END\n`;
      const start =
        table || implicit ? before.lastIndexOf(" 0 0") + 1 : before.lastIndexOf("Y 0") + 2;
      const after = `${before.slice(0, start)}1${before.slice(start + 1)}`;
      let tree, incremental, fresh;
      try {
        tree = parser.parse(before);
        assert.equal(tree.rootNode.hasError, false);
        editTree(tree, before, after);
        let steps = 0;
        parser.setLogger((message) => {
          if (isLog(message, "process")) steps++;
        });
        incremental = parser.parse(after, tree);
        parser.setLogger(null);
        assert.equal(incremental.rootNode.hasError, false);
        fresh = parser.parse(after);
        assert.equal(incremental.rootNode.toString(), fresh.rootNode.toString());
        assert.equal(incremental.rootNode.namedChildren.length, 1);
        if (shape === "module tail") {
          assert.equal(
            incremental.rootNode.namedChildren[0].childrenForFieldName("tail").length,
            count + 1,
          );
        }
        if (implicit) {
          assert.equal(
            incremental.rootNode.descendantsOfType("command")[0].childrenForFieldName("record")
              .length,
            count + 1,
          );
        }
        assert.equal(
          texts(incremental, table ? "table_row" : implicit ? "implicit_record" : "command_name")
            .length,
          implicit
            ? count
            : table
              ? count
              : shape === "ELSEIF" || shape === "ELSE"
                ? count + 1
                : count,
        );
        assert.ok(steps < count / 8, `${shape}: ${steps} parser steps for ${count} rows`);
        t.diagnostic(`${shape}: ${steps} parser steps for ${count} rows`);
      } finally {
        parser.setLogger(null);
        release(tree, incremental, fresh, parser);
      }
    });
  }
}

module.exports = { registerParserRegressions };
