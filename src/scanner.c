#include "tree_sitter/parser.h"

#include "schema.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum TokenType {
  MODULE_NAME,
  INVALID_MODULE,
  COMMAND_NAME,
  INVALID_COMMAND,
  ITEM_NAME,
  HASH_VARIABLE_NAME,
  LITERAL_HASH,
  BARE_WORD,
  VALUE_SEPARATOR,
  END_KEYWORD,
  VARIABLE_KEYWORD,
  DOLLAR_PROG,
  DOLLAR_APPLY,
  BLOCK_KEYWORD,
  APPLY_SIGIL,
  SYS_SIGIL,
  SYS_COMMAND_FRAGMENT,
  APPLY_ARGUMENT_FRAGMENT,
  SEQUENCE_GENERATOR_START,
  GENERATOR_SEPARATOR,
  LITERAL_OPENING_PARENTHESIS,
  PREPROCESSOR_LITERAL,
  CONTINUATION,
  COMMENT,
  UNTERMINATED_SINGLE_QUOTED_STRING,
  UNTERMINATED_DOUBLE_QUOTED_STRING,
  SINGLE_STRING_CONTENT,
  DOUBLE_STRING_CONTENT,
  TEXT_START_OPEN,
  TEXT_START_CLOSE,
  TEXT_END,
  TEXT_FRAGMENT,
  TEXT_CONTENT,
  END_OF_FILE,
  IGNORED_TEXT,
  PREPROCESSOR_RECOVERY_VALUE,
  UNTERMINATED_INPUT_BLOCK,
  DEFINE_KEYWORD,
  ENDDEF_KEYWORD,
  TABLE_START,
  TABLE_ROW_START,
  COMMAND_END,
  MOJIBAKE_BOM,
  ITEM_NAME_BEFORE_ASSIGNMENT,
  TABLE_INDENT,
  DOLLAR_VARIABLE,
  BINARY_SIGN,
  EXPRESSION_UNIT,
  ERROR_SENTINEL,
};

// TEXT bodies are segmented so variables and strings stay visible. Tracking
// the header/body boundary keeps those external tokens safe during recovery,
// when Tree-sitter reports every external symbol as valid.
enum TextState {
  OUTSIDE_TEXT,
  IN_TEXT_HEADER,
  IN_TEXT_BODY,
};

typedef struct {
  uint32_t module;
  uint32_t command;
  uint8_t text_state;
  bool after_missing_end;
  bool in_legacy_text;
  // The non-consuming table boundary already verified this statement's hash
  // argument, so its keyword wins over a schema command such as spaced DEL.
  bool table_variable_pending;
  // Retain physical line-start context across the table indentation token.
  uint32_t table_indent_column;
  uint32_t template_define_depth;
  // A failed dollar candidate has already looked ahead to this line's end.
  // Keep that dependency on its first token, without rescanning the suffix
  // at each subsequent '$('. Clear only when a committed token crosses '\n'.
  bool text_dollar_close_missing;
} Scanner;

static bool ascii_equal(int32_t character, char expected) {
  if (character >= 'a' && character <= 'z') {
    character -= 'a' - 'A';
  }
  if (expected >= 'a' && expected <= 'z') {
    expected -= 'a' - 'A';
  }
  return character == expected;
}

static bool is_schema_character(int32_t character) {
  return (character >= 'a' && character <= 'z') ||
         (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '_';
}

static bool is_horizontal_space(int32_t character) {
  return character == ' ' || character == '\t' || character == '\f' || character == 0xfeff;
}

static bool is_bare_value_suffix(int32_t character) {
  return character == '.' || character == ':' || character == '+' ||
         character == '-' || character == '/' || character == ',' ||
         character == '\\' || character == '*' || character == '^' ||
         character == '&' || character == '|' || character == '?' ||
         character == '\'';
}

static bool is_bare_value_delimiter(int32_t character) {
  return !character || character == ' ' || character == '\t' ||
         character == '\f' || character == '\r' || character == '\n' ||
         character == ';' || character == '!' || character == '=' ||
         character == '#' || character == '$' || character == '@' || character == '\'' ||
         character == '"' ||
         character == '[' || character == ']' || character == '(' ||
         character == ')' || character == '<' || character == '>';
}

static bool is_root_directive_separator(int32_t character) {
  return !character || character == ' ' || character == '\t' ||
         character == '\f' || character == '\r' || character == '\n' ||
         character == ';' || character == '!';
}

static bool is_internal_value_start(int32_t character) {
  return character == '=' || character == '[' || character == ')' ||
         character == '>';
}

static void extend_bare_with_attached_quote(TSLexer *lexer) {
  if (lexer->lookahead != '\'' && lexer->lookahead != '"') {
    return;
  }
  lexer->advance(lexer, false);
  while (
    lexer->lookahead && lexer->lookahead != ' ' &&
    lexer->lookahead != '\t' && lexer->lookahead != '\f' &&
    lexer->lookahead != '\r' && lexer->lookahead != '\n' &&
    lexer->lookahead != ';' && lexer->lookahead != '!' &&
    lexer->lookahead != '#' && lexer->lookahead != '$' &&
    lexer->lookahead != '@' &&
    lexer->lookahead != '[' && lexer->lookahead != ']' &&
    lexer->lookahead != '(' && lexer->lookahead != ')' &&
    lexer->lookahead != '<' && lexer->lookahead != '>'
  ) {
    lexer->advance(lexer, false);
  }
  lexer->mark_end(lexer);
}

static bool contains_word(
  const char *word,
  const char *const *words,
  size_t count
) {
  for (size_t index = 0; index < count; index++) {
    if (strcmp(words[index], word) == 0) {
      return true;
    }
  }
  return false;
}

static bool is_ascii_digit(int32_t character) {
  return character >= '0' && character <= '9';
}

static bool is_numeric_start(int32_t character) {
  return is_ascii_digit(character) || character == '.';
}

static bool starts_calculation(int32_t first, int32_t next) {
  if (first == '.') return is_ascii_digit(next);
  if (first != '+' && first != '-' && first != '*' && first != '/' &&
      first != '^' && first != '&' && first != '|') return false;
  return is_numeric_start(next) || next == '-' || next == '+';
}

static bool is_variable_keyword(const char *word) {
  static const char *const words[] = {
    "DBG", "DEL", "LET", "PRT", "RCL", "STO",
  };
  return contains_word(word, words, sizeof(words) / sizeof(words[0]));
}

static bool is_reserved_statement_word(const char *word) {
  static const char *const control_words[] = {
    "ELSE", "ELSEIF", "ENDIF", "ENDLOOP", "EXIT_ITERATION", "IF", "LOOP",
  };
  return contains_word(
    word,
    control_words,
    sizeof(control_words) / sizeof(control_words[0])
  );
}

static void reset_command(Scanner *scanner) {
  scanner->command = SOFISTIK_UNKNOWN_ID;
  scanner->table_variable_pending = false;
}

static void reset_context(Scanner *scanner) {
  scanner->module = SOFISTIK_UNKNOWN_ID;
  reset_command(scanner);
  scanner->after_missing_end = false;
  scanner->in_legacy_text = false;
  scanner->template_define_depth = 0;
  scanner->text_dollar_close_missing = false;
}

static bool is_template_define(const Scanner *scanner) {
  return scanner->template_define_depth > 0 &&
         scanner->module < SOFISTIK_MODULE_COUNT &&
         strcmp(SOFISTIK_MODULES[scanner->module].name, "TEMPLATE") == 0;
}

static bool emit_unterminated_input_block(Scanner *scanner, TSLexer *lexer) {
  scanner->after_missing_end = true;
  lexer->result_symbol = UNTERMINATED_INPUT_BLOCK;
  return true;
}

static void consume_line(TSLexer *lexer) {
  while (
    lexer->lookahead && lexer->lookahead != '\r' && lexer->lookahead != '\n'
  ) {
    lexer->advance(lexer, false);
  }
}

static bool scan_hash_variable_candidate(TSLexer *lexer) {
  if (lexer->lookahead != '#') {
    return false;
  }
  lexer->advance(lexer, false);

  if (
    (lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
    (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z') ||
    lexer->lookahead == '_'
  ) {
    while (is_schema_character(lexer->lookahead)) {
      lexer->advance(lexer, false);
    }
  } else if (lexer->lookahead >= '0' && lexer->lookahead <= '9') {
    while (lexer->lookahead >= '0' && lexer->lookahead <= '9') {
      lexer->advance(lexer, false);
    }
  } else {
    return false;
  }

  if (lexer->lookahead != '(') {
    return true;
  }
  unsigned depth = 0;
  do {
    if (lexer->lookahead == '(') {
      depth++;
    } else if (lexer->lookahead == ')') {
      depth--;
    } else if (
      !lexer->lookahead || lexer->lookahead == '\r' ||
      lexer->lookahead == '\n'
    ) {
      return false;
    }
    lexer->advance(lexer, false);
  } while (depth > 0);
  return true;
}

static bool scan_define_marker(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  const char *word
);

static bool scan_hash_token(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  bool text_context
) {
  if (lexer->lookahead != '#') {
    return false;
  }
  lexer->advance(lexer, false);
  if (!valid_symbols[COMMAND_END]) {
    lexer->mark_end(lexer);
  }
  if (lexer->lookahead == '(') {
    return false;
  }

  char word[16] = {0};
  size_t length = 0;
  if (
    (lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
    (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z') ||
    lexer->lookahead == '_'
  ) {
    while (is_schema_character(lexer->lookahead)) {
      int32_t character = lexer->lookahead;
      if (length + 1 < sizeof(word) && character < 128) {
        if (character >= 'a' && character <= 'z') {
          character -= 'a' - 'A';
        }
        word[length++] = (char)character;
      }
      lexer->advance(lexer, false);
    }
  } else if (lexer->lookahead >= '0' && lexer->lookahead <= '9') {
    while (lexer->lookahead >= '0' && lexer->lookahead <= '9') {
      lexer->advance(lexer, false);
    }
  } else {
    if (!valid_symbols[LITERAL_HASH]) {
      if (valid_symbols[TABLE_ROW_START]) {
        lexer->result_symbol = TABLE_ROW_START;
        return true;
      }
      return false;
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = LITERAL_HASH;
    return true;
  }

  if (
    valid_symbols[COMMAND_END] &&
    (strcmp(word, "IF") == 0 || strcmp(word, "ELSEIF") == 0 ||
     strcmp(word, "ELSE") == 0 || strcmp(word, "ENDIF") == 0 ||
     strcmp(word, "ENDDEF") == 0 ||
     (strcmp(word, "DEFINE") == 0 && !valid_symbols[DEFINE_KEYWORD])) &&
    is_root_directive_separator(lexer->lookahead)
  ) {
    lexer->result_symbol = COMMAND_END;
    return true;
  }

  if (
    !text_context &&
    ((valid_symbols[DEFINE_KEYWORD] && strcmp(word, "DEFINE") == 0) ||
     (valid_symbols[ENDDEF_KEYWORD] && strcmp(word, "ENDDEF") == 0)) &&
    is_root_directive_separator(lexer->lookahead)
  ) {
    return scan_define_marker(scanner, lexer, valid_symbols, word);
  }

  static const char *const preprocessor_words[] = {
    "DEFINE", "ELSE", "ELSEIF", "ENDDEF", "ENDIF", "IF", "INCLUDE", "UNDEF",
  };
  if (
    contains_word(
      word,
      preprocessor_words,
      sizeof(preprocessor_words) / sizeof(preprocessor_words[0])
    )
  ) {
    if (text_context && valid_symbols[LITERAL_HASH]) {
      lexer->result_symbol = LITERAL_HASH;
      return true;
    }
    if (
      valid_symbols[COMMAND_NAME] || valid_symbols[INVALID_COMMAND] ||
      valid_symbols[COMMAND_END]
    ) {
      return false;
    }
  }
  if (!valid_symbols[HASH_VARIABLE_NAME]) {
    if (valid_symbols[TABLE_ROW_START]) {
      lexer->result_symbol = TABLE_ROW_START;
      return true;
    }
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = HASH_VARIABLE_NAME;
  return true;
}

enum SubstitutionCandidate {
  SUBSTITUTION_LITERAL,
  SUBSTITUTION_COMPLETE,
  SUBSTITUTION_QUOTE_BOUNDARY,
  SUBSTITUTION_TEXT,
};

// After '$' or '#', check for a balanced substitution before emitting a
// dollar variable or letting the grammar parse a formatted value.
static enum SubstitutionCandidate scan_substitution_candidate(
  TSLexer *lexer,
  int32_t sigil,
  int32_t quote
) {
  if (lexer->lookahead != '(') {
    return SUBSTITUTION_TEXT;
  }
  lexer->advance(lexer, false);
  if (sigil == '#') {
    while (is_horizontal_space(lexer->lookahead)) {
      lexer->advance(lexer, false);
    }
  }
  if (lexer->lookahead == ')') {
    return SUBSTITUTION_LITERAL;
  }

  uint32_t depth = 1;
  while (
    lexer->lookahead &&
    lexer->lookahead != '\r' && lexer->lookahead != '\n'
  ) {
    // A quoted caption can contain punctuation that would start a comment
    // or a new string if handed to the expression grammar.
    if (sigil == '#') {
      if (lexer->lookahead == '!' || lexer->lookahead == '\'' || lexer->lookahead == '"') {
        return SUBSTITUTION_LITERAL;
      }
      if (lexer->lookahead == '#' || lexer->lookahead == '$') {
        int32_t marker = lexer->lookahead;
        lexer->advance(lexer, false);
        if (lexer->lookahead != '(' && (marker == '$' || !is_schema_character(lexer->lookahead))) {
          return SUBSTITUTION_LITERAL;
        }
        continue;
      }
    }
    if (quote && lexer->lookahead == quote) {
      // Only a doubled quote belongs to this candidate. Keep a single
      // closing quote outside literal content when the substitution is open.
      lexer->mark_end(lexer);
      lexer->advance(lexer, false);
      if (lexer->lookahead != quote) {
        return SUBSTITUTION_QUOTE_BOUNDARY;
      }
    } else if (lexer->lookahead == '(') {
      depth++;
    } else if (lexer->lookahead == ')' && --depth == 0) {
      lexer->advance(lexer, false);
      return SUBSTITUTION_COMPLETE;
    }
    lexer->advance(lexer, false);
  }
  return SUBSTITUTION_LITERAL;
}

static bool emit_dollar_variable(TSLexer *lexer) {
  lexer->mark_end(lexer);
  lexer->result_symbol = DOLLAR_VARIABLE;
  return true;
}

static bool remaining_line_needs_record(TSLexer *lexer) {
  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n'
  ) {
    // Unknown-module include fragments still contain strings, comments and
    // continued records. Keep those values visible instead of swallowing the
    // line in IGNORED_TEXT; the regular scanner protects markers in strings.
    if (
      lexer->lookahead == '\'' || lexer->lookahead == '"' ||
      lexer->lookahead == '!'
    ) {
      return true;
    }
    if (lexer->lookahead == '$') {
      lexer->advance(lexer, false);
      enum SubstitutionCandidate candidate = scan_substitution_candidate(lexer, '$', 0);
      if (candidate == SUBSTITUTION_COMPLETE || candidate == SUBSTITUTION_TEXT) {
        return true;
      }
      // Malformed substitutions remain neutral outside any module. A later
      // comment must not promote the invalid prefix into a parsed record.
      return false;
    }
    if (lexer->lookahead == '/') {
      lexer->advance(lexer, false);
      if (lexer->lookahead == '/') {
        return true;
      }
      continue;
    }
    if (lexer->lookahead == '#' && scan_hash_variable_candidate(lexer)) {
      return true;
    }
    lexer->advance(lexer, false);
  }
  return false;
}

static bool scan_string_candidate(TSLexer *lexer, int32_t quote) {
  if (lexer->lookahead != quote) {
    return false;
  }
  lexer->advance(lexer, false);
  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n'
  ) {
    if (lexer->lookahead != quote) {
      lexer->advance(lexer, false);
      continue;
    }
    lexer->advance(lexer, false);
    if (lexer->lookahead == quote) {
      lexer->advance(lexer, false);
      continue;
    }
    return true;
  }
  return false;
}

static bool scan_root_command_fragment(
  TSLexer *lexer,
  const bool *valid_symbols,
  bool system_command
) {
  enum TokenType fragment = system_command
    ? SYS_COMMAND_FRAGMENT : APPLY_ARGUMENT_FRAGMENT;
  bool has_content = false;

  while (
    lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
    lexer->lookahead == '\f'
  ) {
    lexer->advance(lexer, true);
  }

  if (!lexer->lookahead && valid_symbols[END_OF_FILE]) {
    lexer->result_symbol = END_OF_FILE;
    return true;
  }

  if (lexer->lookahead == '\'' || lexer->lookahead == '"') {
    // Keep complete quoted strings and their substitutions visible. An open
    // shell quote is literal command text. Commit only that quote so later
    // substitutions still get their own tokens, including in Windows It's.
    int32_t quote = lexer->lookahead;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    while (
      lexer->lookahead && lexer->lookahead != '\r' &&
      lexer->lookahead != '\n'
    ) {
      if (lexer->lookahead != quote) {
        lexer->advance(lexer, false);
        continue;
      }
      lexer->advance(lexer, false);
      if (lexer->lookahead == quote) {
        lexer->advance(lexer, false);
        continue;
      }
      return false;
    }
    lexer->result_symbol = fragment;
    return true;
  }

  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n'
  ) {
    if (lexer->lookahead == '\'' || lexer->lookahead == '"') {
      break;
    }
    if (!system_command && lexer->lookahead == ';') {
      break;
    }
    if (!system_command && lexer->lookahead == '!') {
      if (has_content) {
        break;
      }
      consume_line(lexer);
      lexer->mark_end(lexer);
      lexer->result_symbol = COMMENT;
      return true;
    }
    if (!system_command && lexer->lookahead == '/') {
      lexer->advance(lexer, false);
      if (lexer->lookahead == '/') {
        if (has_content) {
          break;
        }
        consume_line(lexer);
        lexer->mark_end(lexer);
        lexer->result_symbol = COMMENT;
        return true;
      }
      has_content = true;
      lexer->mark_end(lexer);
      continue;
    }
    if (lexer->lookahead == '$') {
      if (has_content) {
        lexer->advance(lexer, false);
        if (lexer->lookahead == '(' || !system_command) {
          break;
        }
      } else {
        lexer->advance(lexer, false);
        enum SubstitutionCandidate candidate = scan_substitution_candidate(lexer, '$', 0);
        if (candidate == SUBSTITUTION_COMPLETE) {
          return emit_dollar_variable(lexer);
        }
        if (!system_command && candidate == SUBSTITUTION_TEXT) {
          consume_line(lexer);
          lexer->mark_end(lexer);
          lexer->result_symbol = COMMENT;
          return true;
        }
      }
      has_content = true;
      lexer->mark_end(lexer);
      continue;
    }
    lexer->advance(lexer, false);
    has_content = true;
    lexer->mark_end(lexer);
  }

  if (!has_content) {
    return false;
  }
  lexer->result_symbol = fragment;
  return true;
}

static bool scan_unterminated_string(TSLexer *lexer, const bool *valid_symbols) {
  int32_t quote = lexer->lookahead;
  enum TokenType unterminated = quote == '\''
    ? UNTERMINATED_SINGLE_QUOTED_STRING
    : UNTERMINATED_DOUBLE_QUOTED_STRING;
  if (
    (quote != '\'' && quote != '"') ||
    !valid_symbols[unterminated]
  ) {
    return false;
  }

  lexer->advance(lexer, false);
  if (lexer->lookahead == quote) {
    return false;
  }
  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n'
  ) {
    if (lexer->lookahead != quote) {
      lexer->advance(lexer, false);
      continue;
    }
    lexer->advance(lexer, false);
    if (lexer->lookahead == quote) {
      lexer->advance(lexer, false);
      continue;
    }
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = unterminated;
  return true;
}

static bool scan_interpolated_string_content(
  TSLexer *lexer,
  int32_t quote,
  enum TokenType result_symbol
) {
  bool has_content = false;

  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n'
  ) {
    if (lexer->lookahead == quote) {
      lexer->mark_end(lexer);
      lexer->advance(lexer, false);
      if (lexer->lookahead == quote) {
        lexer->advance(lexer, false);
        has_content = true;
        continue;
      }
      if (!has_content) {
        return false;
      }
      lexer->result_symbol = result_symbol;
      return true;
    }

    if (lexer->lookahead == '$' || lexer->lookahead == '#') {
      int32_t sigil = lexer->lookahead;
      lexer->mark_end(lexer);
      if (has_content) {
        lexer->advance(lexer, false);
        if (lexer->lookahead == '(') {
          // Probe each candidate from its own token boundary. That permits
          // quote checkpoints without moving the end of preceding content.
          lexer->result_symbol = result_symbol;
          return true;
        }
        continue;
      }
      lexer->advance(lexer, false);
      enum SubstitutionCandidate candidate = scan_substitution_candidate(lexer, sigil, quote);
      if (candidate == SUBSTITUTION_QUOTE_BOUNDARY) {
        lexer->result_symbol = result_symbol;
        return true;
      }
      if (candidate == SUBSTITUTION_COMPLETE) {
        // Let the grammar parse the expression only after checking that its
        // matching ')' occurs inside this string.
        if (sigil == '#') return false;
        return emit_dollar_variable(lexer);
      }
      has_content = true;
      continue;
    }

    lexer->advance(lexer, false);
    has_content = true;
  }

  if (!has_content) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = result_symbol;
  return true;
}

static bool scan_slash_comment(TSLexer *lexer, const bool *valid_symbols) {
  lexer->advance(lexer, false);
  if (lexer->lookahead != '/') {
    if (valid_symbols[TABLE_ROW_START]) {
      lexer->result_symbol = TABLE_ROW_START;
      return true;
    }
    if (valid_symbols[BARE_WORD]) {
      if (starts_calculation('/', lexer->lookahead)) return false;
      while (!is_bare_value_delimiter(lexer->lookahead)) {
        lexer->advance(lexer, false);
      }
      lexer->mark_end(lexer);
      lexer->result_symbol = BARE_WORD;
      return true;
    }
    return false;
  }
  lexer->advance(lexer, false);
  consume_line(lexer);
  lexer->mark_end(lexer);
  lexer->result_symbol = COMMENT;
  return true;
}

static uint32_t find_module(const char *name) {
  uint32_t left = 0;
  uint32_t right = SOFISTIK_MODULE_COUNT;
  while (left < right) {
    uint32_t middle = left + (right - left) / 2;
    int comparison = strcmp(SOFISTIK_MODULES[middle].name, name);
    if (comparison < 0) {
      left = middle + 1;
    } else if (comparison > 0) {
      right = middle;
    } else {
      return middle;
    }
  }
  return SOFISTIK_UNKNOWN_ID;
}

static uint32_t find_command_in_range(
  uint32_t start,
  uint32_t count,
  const char *name
) {
  uint32_t left = start;
  uint32_t right = start + count;
  while (left < right) {
    uint32_t middle = left + (right - left) / 2;
    int comparison = strcmp(SOFISTIK_COMMANDS[middle].name, name);
    if (comparison < 0) {
      left = middle + 1;
    } else if (comparison > 0) {
      right = middle;
    } else {
      return middle;
    }
  }
  return SOFISTIK_UNKNOWN_ID;
}

static uint32_t find_command(uint32_t module, const char *name) {
  if (module >= SOFISTIK_MODULE_COUNT) {
    return SOFISTIK_UNKNOWN_ID;
  }
  const SofistikModuleSchema *schema = &SOFISTIK_MODULES[module];
  uint32_t command = find_command_in_range(
    schema->command_start,
    schema->command_count,
    name
  );
  if (command != SOFISTIK_UNKNOWN_ID) {
    return command;
  }
  return find_command_in_range(
    SOFISTIK_BASIC_COMMAND_START,
    SOFISTIK_BASIC_COMMAND_COUNT,
    name
  );
}

static uint32_t find_item(uint32_t command, const char *name) {
  if (command >= SOFISTIK_COMMAND_COUNT) {
    return SOFISTIK_UNKNOWN_ID;
  }
  const SofistikCommandSchema *schema = &SOFISTIK_COMMANDS[command];
  uint32_t left = schema->item_start;
  uint32_t right = schema->item_start + schema->item_count;
  while (left < right) {
    uint32_t middle = left + (right - left) / 2;
    int comparison = strcmp(SOFISTIK_ITEMS[middle], name);
    if (comparison < 0) {
      left = middle + 1;
    } else if (comparison > 0) {
      right = middle;
    } else {
      return middle;
    }
  }
  return SOFISTIK_UNKNOWN_ID;
}

static bool is_command_value(uint32_t command, const char *name) {
  if (command >= SOFISTIK_COMMAND_COUNT) {
    return false;
  }
  const SofistikCommandSchema *schema = &SOFISTIK_COMMANDS[command];
  uint32_t left = schema->value_start;
  uint32_t right = schema->value_start + schema->value_count;
  while (left < right) {
    uint32_t middle = left + (right - left) / 2;
    int comparison = strcmp(SOFISTIK_COMMAND_VALUES[middle], name);
    if (comparison < 0) {
      left = middle + 1;
    } else if (comparison > 0) {
      right = middle;
    } else {
      return true;
    }
  }
  return false;
}

static bool is_heading_command(uint32_t command) {
  if (command >= SOFISTIK_COMMAND_COUNT) {
    return false;
  }
  const char *name = SOFISTIK_COMMANDS[command].name;
  return strcmp(name, "HEAD") == 0 || strcmp(name, "KOPF") == 0;
}

static bool is_text_value_command(uint32_t command) {
  if (command >= SOFISTIK_COMMAND_COUNT) {
    return false;
  }
  const char *name = SOFISTIK_COMMANDS[command].name;
  return strcmp(name, "TXA") == 0 || strcmp(name, "TXAB") == 0 ||
         strcmp(name, "TXB") == 0 || strcmp(name, "TXBB") == 0 ||
         strcmp(name, "TXE") == 0 || strcmp(name, "TXEB") == 0;
}

static bool is_legacy_text_start(uint32_t command) {
  if (command >= SOFISTIK_COMMAND_COUNT) {
    return false;
  }
  const char *name = SOFISTIK_COMMANDS[command].name;
  return strcmp(name, "TXAB") == 0 || strcmp(name, "TXBB") == 0 ||
         strcmp(name, "TXEB") == 0;
}

static bool scan_non_word_bare(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  bool *reserved_root_word,
  bool *defer_to_internal_lexer,
  uint32_t skipped_columns
) {
  if (
    is_schema_character(lexer->lookahead) ||
    is_bare_value_delimiter(lexer->lookahead)
  ) {
    return false;
  }

  bool can_terminate_input = valid_symbols[UNTERMINATED_INPUT_BLOCK];
  bool in_value = valid_symbols[BARE_WORD] &&
    (!valid_symbols[IGNORED_TEXT] ||
     scanner->command != SOFISTIK_UNKNOWN_ID || is_template_define(scanner));
  char prefix[16] = {0};
  size_t length = 0;
  bool complete_prefix = true;
  if (lexer->lookahead == 0x00ef && valid_symbols[MOJIBAKE_BOM]) {
    lexer->advance(lexer, false);
    if (lexer->lookahead == 0x00bb) {
      lexer->advance(lexer, false);
      if (lexer->lookahead == 0x00bf) {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        lexer->result_symbol = MOJIBAKE_BOM;
        return true;
      }
    }
    // An incomplete candidate is ordinary text, including the prefix that
    // was consumed above. It must not resolve to an ASCII root directive.
    complete_prefix = false;
  }
  while (!is_bare_value_delimiter(lexer->lookahead)) {
    int32_t character = lexer->lookahead;
    if (length + 1 < sizeof(prefix) && character < 128) {
      if (character >= 'a' && character <= 'z') {
        character -= 'a' - 'A';
      }
      prefix[length++] = (char)character;
    } else {
      complete_prefix = false;
    }
    lexer->advance(lexer, false);
    // Let the internal lexer split arithmetic next to variables and units.
    // Stop before scanning the rest of the chain on every operator.
    if (in_value && length == 1 && starts_calculation(character, lexer->lookahead)) {
      // The sign of a separate field belongs to its number. After an
      // adjacent operand, keep subtraction and addition out of that number.
      if (valid_symbols[BINARY_SIGN] && (character == '+' || character == '-') && !skipped_columns &&
          !valid_symbols[TABLE_ROW_START] && is_numeric_start(lexer->lookahead)) {
        lexer->mark_end(lexer);
        lexer->result_symbol = BINARY_SIGN;
        return true;
      }
      *defer_to_internal_lexer = true;
      return false;
    }
  }
  prefix[length] = '\0';
  if (!complete_prefix) {
    prefix[0] = '\0';
  }

  if (!(valid_symbols[BARE_WORD] && !valid_symbols[IGNORED_TEXT])) {
    if (
      valid_symbols[APPLY_SIGIL] &&
      (strcmp(prefix, "+APPLY") == 0 || strcmp(prefix, "-APPLY") == 0)
    ) {
      lexer->mark_end(lexer);
      reset_context(scanner);
      lexer->result_symbol = APPLY_SIGIL;
      return true;
    }
    if (
      valid_symbols[SYS_SIGIL] &&
      (strcmp(prefix, "+SYS") == 0 || strcmp(prefix, "-SYS") == 0 ||
       strcmp(prefix, "*SYS") == 0)
    ) {
      lexer->mark_end(lexer);
      reset_context(scanner);
      lexer->result_symbol = SYS_SIGIL;
      return true;
    }
  }

  if (
    in_value && (prefix[0] == ':' || prefix[0] == '~' || prefix[0] == '\\') &&
    ((prefix[1] >= 'A' && prefix[1] <= 'Z') || prefix[1] == '_')
  ) {
    *defer_to_internal_lexer = true;
    return false;
  }

  if (
    (strcmp(prefix, "+PROG") == 0 || strcmp(prefix, "-PROG") == 0 ||
     strcmp(prefix, "+APPLY") == 0 || strcmp(prefix, "-APPLY") == 0 ||
     strcmp(prefix, "+SYS") == 0 || strcmp(prefix, "-SYS") == 0 ||
     strcmp(prefix, "*SYS") == 0) &&
    is_root_directive_separator(lexer->lookahead)
  ) {
    if (valid_symbols[COMMAND_END]) {
      lexer->result_symbol = COMMAND_END;
      return true;
    }
    if (can_terminate_input) {
      return emit_unterminated_input_block(scanner, lexer);
    }
    bool at_root_line_start =
      lexer->get_column(lexer) == skipped_columns + strlen(prefix);
    if (
      valid_symbols[BARE_WORD] && !valid_symbols[IGNORED_TEXT] &&
      !at_root_line_start && !scanner->after_missing_end
    ) {
      lexer->mark_end(lexer);
      lexer->result_symbol = BARE_WORD;
      return true;
    }
    if (
      strcmp(prefix, "+APPLY") == 0 || strcmp(prefix, "-APPLY") == 0 ||
      strcmp(prefix, "+SYS") == 0 || strcmp(prefix, "-SYS") == 0 ||
      strcmp(prefix, "*SYS") == 0
    ) {
      reset_context(scanner);
    }
    *reserved_root_word = true;
    return false;
  }

  if (!valid_symbols[BARE_WORD]) {
    return false;
  }

  if (
    valid_symbols[IGNORED_TEXT] &&
    scanner->command == SOFISTIK_UNKNOWN_ID && !is_template_define(scanner)
  ) {
    extend_bare_with_attached_quote(lexer);
    lexer->mark_end(lexer);
    if (
      scanner->module == SOFISTIK_UNKNOWN_ID &&
      remaining_line_needs_record(lexer)
    ) {
      lexer->result_symbol = BARE_WORD;
      return true;
    }
    return false;
  }

  extend_bare_with_attached_quote(lexer);
  lexer->mark_end(lexer);
  lexer->result_symbol = BARE_WORD;
  return true;
}

static bool is_global_command(const char *name) {
  uint32_t left = 0;
  uint32_t right = SOFISTIK_GLOBAL_COMMAND_COUNT;
  while (left < right) {
    uint32_t middle = left + (right - left) / 2;
    int comparison = strcmp(SOFISTIK_GLOBAL_COMMANDS[middle], name);
    if (comparison < 0) {
      left = middle + 1;
    } else if (comparison > 0) {
      right = middle;
    } else {
      return true;
    }
  }
  return false;
}

static bool read_word(
  TSLexer *lexer,
  char *word,
  size_t capacity,
  bool *contextual,
  bool *followed_by_hash,
  bool mark_word_end
) {
  if (!is_schema_character(lexer->lookahead)) {
    return false;
  }

  size_t length = 0;
  bool overflow = false;
  while (is_schema_character(lexer->lookahead)) {
    int32_t character = lexer->lookahead;
    if (length + 1 < capacity) {
      if (character >= 'a' && character <= 'z') {
        character -= 'a' - 'A';
      }
      word[length++] = (char)character;
    } else {
      overflow = true;
    }
    lexer->advance(lexer, false);
  }
  word[length] = '\0';

  *followed_by_hash = lexer->lookahead == '#';
  *contextual = !overflow && !is_bare_value_suffix(lexer->lookahead);
  if (!*contextual) {
    while (!is_bare_value_delimiter(lexer->lookahead)) {
      int32_t character = lexer->lookahead;
      if (length + 1 < capacity && character < 128) {
        if (character >= 'a' && character <= 'z') {
          character -= 'a' - 'A';
        }
        word[length++] = (char)character;
      } else {
        overflow = true;
      }
      lexer->advance(lexer, false);
    }
    word[length] = '\0';
    if (overflow) {
      word[0] = '\0';
    }
  }
  if (mark_word_end) {
    lexer->mark_end(lexer);
  }
  return true;
}

static bool scan_table_start(const Scanner *scanner, TSLexer *lexer) {
  while (true) {
    while (
      lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
      lexer->lookahead == '\f' || lexer->lookahead == 0xfeff
    ) {
      lexer->advance(lexer, false);
    }
    if (
      !lexer->lookahead || lexer->lookahead == '\r' ||
      lexer->lookahead == '\n' || lexer->lookahead == ';' ||
      lexer->lookahead == '!'
    ) {
      break;
    }
    if (lexer->lookahead == 0x00ef) {
      lexer->advance(lexer, false);
      if (lexer->lookahead != 0x00bb) {
        return false;
      }
      lexer->advance(lexer, false);
      if (lexer->lookahead != 0x00bf) {
        return false;
      }
      lexer->advance(lexer, false);
      continue;
    }
    if (lexer->lookahead == '$') {
      lexer->advance(lexer, false);
      if (lexer->lookahead == '(') {
        return false;
      }
      break;
    }
    if (lexer->lookahead == '/') {
      lexer->advance(lexer, false);
      if (lexer->lookahead != '/') {
        return false;
      }
      break;
    }
    char word[128] = {0};
    bool contextual = false;
    bool followed_by_hash = false;
    if (
      !read_word(
        lexer, word, sizeof(word), &contextual, &followed_by_hash, false
      ) ||
      find_item(scanner->command, word) == SOFISTIK_UNKNOWN_ID
    ) {
      return false;
    }
  }
  return true;
}

static bool scan_item_name(
  const Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  uint32_t item
) {
  if (valid_symbols[ITEM_NAME_BEFORE_ASSIGNMENT]) {
    uint32_t left = 0;
    uint32_t right = SOFISTIK_ASSIGNED_ITEM_COLLISION_COUNT;
    while (left < right) {
      uint32_t middle = left + (right - left) / 2;
      if (SOFISTIK_ASSIGNED_ITEM_COLLISIONS[middle].item < item) {
        left = middle + 1;
      } else {
        right = middle;
      }
    }
    if (left < SOFISTIK_ASSIGNED_ITEM_COLLISION_COUNT &&
        SOFISTIK_ASSIGNED_ITEM_COLLISIONS[left].item == item) {
      while (lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\f') {
        lexer->advance(lexer, false);
      }
      if (lexer->lookahead == '=') {
        // Keep the item's existing end mark. The parser can consume '=' and
        // the value normally after an item whose next word is an enum/item collision.
        lexer->advance(lexer, false);
        while (lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\f') {
          lexer->advance(lexer, false);
        }
        char value[128] = {0};
        bool contextual = false;
        bool followed_by_hash = false;
        if (read_word(lexer, value, sizeof(value), &contextual, &followed_by_hash, false) &&
            contextual && is_root_directive_separator(lexer->lookahead)) {
          for (uint32_t index = left; index < SOFISTIK_ASSIGNED_ITEM_COLLISION_COUNT; index++) {
            const SofistikAssignedItemCollision *collision = &SOFISTIK_ASSIGNED_ITEM_COLLISIONS[index];
            if (collision->item != item) break;
            if (strcmp(collision->value, value) == 0) {
              lexer->result_symbol = ITEM_NAME_BEFORE_ASSIGNMENT;
              return true;
            }
          }
        }
        lexer->result_symbol = ITEM_NAME;
        return true;
      }
    }
  }

  lexer->result_symbol = valid_symbols[TABLE_START] && scan_table_start(scanner, lexer)
    ? TABLE_START : ITEM_NAME;
  return true;
}

static bool scan_structured_command_end(TSLexer *lexer) {
  int32_t marker = lexer->lookahead;
  lexer->advance(lexer, false);
  if (marker == '<' && (lexer->lookahead == '/' || lexer->lookahead == '\\')) {
    lexer->advance(lexer, false);
  }
  if (marker == '@' && (lexer->lookahead == ' ' || lexer->lookahead == '\t')) {
    return true;
  }
  char word[16] = {0};
  size_t length = 0;
  while (is_schema_character(lexer->lookahead)) {
    if (length + 1 >= sizeof(word)) {
      return false;
    }
    int32_t character = lexer->lookahead;
    if (character >= 'a' && character <= 'z') {
      character -= 'a' - 'A';
    }
    word[length++] = (char)character;
    lexer->advance(lexer, false);
  }
  if (marker == '@') {
    return strcmp(word, "KEY") == 0 || strcmp(word, "CDB") == 0;
  }
  return (strcmp(word, "PICT") == 0 && lexer->lookahead == '>') ||
    (strcmp(word, "TEXT") == 0 &&
     (lexer->lookahead == '>' || lexer->lookahead == ',' ||
      lexer->lookahead == ' ' || lexer->lookahead == '\t'));
}

static bool scan_word(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  bool *reserved_root_word,
  bool *defer_to_internal_lexer,
  bool at_line_start,
  bool line_start_known,
  uint32_t skipped_columns
) {
  // A numeric operand cannot be a schema name. Avoid looking through the
  // entire remaining calculation each time an operator ends a number.
  if (valid_symbols[BARE_WORD] && !valid_symbols[TABLE_ROW_START] &&
      !valid_symbols[COMMAND_END] && !valid_symbols[IGNORED_TEXT] &&
      is_ascii_digit(lexer->lookahead)) {
    *defer_to_internal_lexer = true;
    return false;
  }
  char word[128] = {0};
  bool contextual = false;
  bool followed_by_hash = false;
  bool can_terminate_input = valid_symbols[UNTERMINATED_INPUT_BLOCK];
  bool can_end_command = valid_symbols[COMMAND_END];
  if (!read_word(
        lexer,
        word,
        sizeof(word),
        &contextual,
        &followed_by_hash,
        !can_terminate_input && !can_end_command && !valid_symbols[TABLE_ROW_START]
      )) {
    return false;
  }
  bool reserved_root_statement =
    strcmp(word, "PROG") == 0 || strcmp(word, "APPLY") == 0 ||
    strcmp(word, "SYS") == 0;

  if (
    scanner->table_variable_pending && valid_symbols[VARIABLE_KEYWORD] &&
    is_variable_keyword(word)
  ) {
    scanner->table_variable_pending = false;
    lexer->mark_end(lexer);
    lexer->result_symbol = VARIABLE_KEYWORD;
    return true;
  }

  if (valid_symbols[TABLE_ROW_START] && contextual && is_variable_keyword(word)) {
    while (
      lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
      lexer->lookahead == '\f'
    ) {
      lexer->advance(lexer, false);
    }
    if (can_end_command && scan_hash_variable_candidate(lexer)) {
      reset_command(scanner);
      scanner->table_variable_pending = true;
      lexer->result_symbol = COMMAND_END;
      return true;
    }
    // A schema command such as DEL QUAD still closes the table. Without a
    // hash argument, other variable-looking names remain ordinary cells.
    lexer->result_symbol = can_end_command && find_command(scanner->module, word) != SOFISTIK_UNKNOWN_ID
      ? COMMAND_END : TABLE_ROW_START;
    return true;
  }

  if (
    can_end_command && contextual &&
    (!scanner->in_legacy_text || strcmp(word, "TXEN") == 0 ||
     strcmp(word, "END") == 0 || strcmp(word, "ENDE") == 0 || reserved_root_statement)
  ) {
    uint32_t command = find_command(scanner->module, word);
    bool foreign_command =
      command == SOFISTIK_UNKNOWN_ID &&
      find_item(scanner->command, word) == SOFISTIK_UNKNOWN_ID &&
      !is_command_value(scanner->command, word) &&
      !is_text_value_command(scanner->command) &&
      !is_template_define(scanner) &&
      (is_global_command(word) ||
       (scanner->module < SOFISTIK_MODULE_COUNT &&
        strcmp(SOFISTIK_MODULES[scanner->module].name, "TEMPLATE") == 0 &&
        (!is_heading_command(scanner->command) ||
         lexer->get_column(lexer) == skipped_columns + strlen(word))));
    if (
      command != SOFISTIK_UNKNOWN_ID || foreign_command ||
      reserved_root_statement || is_reserved_statement_word(word) ||
      strcmp(word, "END") == 0 || strcmp(word, "ENDE") == 0
    ) {
      // A schema command such as DEL QUAD must end its predecessor. Only an
      // attached hash, or a name without a module command, remains auxiliary.
      bool auxiliary_variable = is_variable_keyword(word) &&
        (followed_by_hash || command == SOFISTIK_UNKNOWN_ID);
      if (foreign_command && !auxiliary_variable) {
        reset_command(scanner);
      }
      if (!auxiliary_variable) {
        lexer->result_symbol = COMMAND_END;
        return true;
      }
    }
  }
  if (valid_symbols[TABLE_ROW_START]) {
    lexer->result_symbol = TABLE_ROW_START;
    return true;
  }
  if (can_end_command) {
    lexer->mark_end(lexer);
  }
  if (
    valid_symbols[BARE_WORD] &&
    (!valid_symbols[IGNORED_TEXT] ||
     scanner->command != SOFISTIK_UNKNOWN_ID || is_template_define(scanner)) &&
    is_ascii_digit(word[0])
  ) {
    *defer_to_internal_lexer = true;
    return false;
  }
  if (!contextual) {
    uint32_t item = valid_symbols[ITEM_NAME]
      ? find_item(scanner->command, word)
      : SOFISTIK_UNKNOWN_ID;
    if (item != SOFISTIK_UNKNOWN_ID) {
      lexer->mark_end(lexer);
      return scan_item_name(scanner, lexer, valid_symbols, item);
    }
    if (valid_symbols[BARE_WORD]) {
      if (
        valid_symbols[IGNORED_TEXT] &&
        scanner->command == SOFISTIK_UNKNOWN_ID && !is_template_define(scanner)
      ) {
        extend_bare_with_attached_quote(lexer);
        if (
          scanner->module == SOFISTIK_UNKNOWN_ID &&
          remaining_line_needs_record(lexer)
        ) {
          lexer->result_symbol = BARE_WORD;
          return true;
        }
        return false;
      }
      extend_bare_with_attached_quote(lexer);
      lexer->result_symbol = BARE_WORD;
      return true;
    }
    return false;
  }
  if (can_terminate_input && reserved_root_statement) {
    return emit_unterminated_input_block(scanner, lexer);
  }
  if (can_terminate_input) {
    lexer->mark_end(lexer);
  }
  if (!(valid_symbols[BARE_WORD] && !valid_symbols[IGNORED_TEXT])) {
    if (valid_symbols[APPLY_SIGIL] && strcmp(word, "APPLY") == 0) {
      reset_context(scanner);
      lexer->result_symbol = APPLY_SIGIL;
      return true;
    }
    if (valid_symbols[SYS_SIGIL] && strcmp(word, "SYS") == 0) {
      reset_context(scanner);
      lexer->result_symbol = SYS_SIGIL;
      return true;
    }
  }
  if (valid_symbols[END_KEYWORD] &&
      (strcmp(word, "END") == 0 || strcmp(word, "ENDE") == 0)) {
    reset_command(scanner);
    scanner->in_legacy_text = false;
    lexer->result_symbol = END_KEYWORD;
    return true;
  }

  if (valid_symbols[MODULE_NAME] || valid_symbols[INVALID_MODULE]) {
    uint32_t module = find_module(word);
    reset_context(scanner);
    if (module != SOFISTIK_UNKNOWN_ID && valid_symbols[MODULE_NAME]) {
      scanner->module = module;
      lexer->result_symbol = MODULE_NAME;
      return true;
    }
    if (valid_symbols[INVALID_MODULE]) {
      lexer->result_symbol = INVALID_MODULE;
      return true;
    }
  }

  if (scanner->in_legacy_text) {
    if (
      valid_symbols[COMMAND_NAME] && valid_symbols[END_KEYWORD] &&
      strcmp(word, "TXEN") == 0
    ) {
      uint32_t command = find_command(scanner->module, word);
      if (command != SOFISTIK_UNKNOWN_ID) {
        scanner->command = command;
        scanner->in_legacy_text = false;
        lexer->result_symbol = COMMAND_NAME;
        return true;
      }
    }
    if (valid_symbols[BARE_WORD]) {
      extend_bare_with_attached_quote(lexer);
      lexer->result_symbol = BARE_WORD;
      return true;
    }
    return false;
  }

  if (
    followed_by_hash && valid_symbols[VARIABLE_KEYWORD] &&
    is_variable_keyword(word)
  ) {
    lexer->result_symbol = VARIABLE_KEYWORD;
    return true;
  }

  if (reserved_root_statement) {
    if (!line_start_known && scanner->command != SOFISTIK_UNKNOWN_ID) {
      at_line_start =
        lexer->get_column(lexer) == skipped_columns + strlen(word);
    }
    if (
      scanner->after_missing_end || at_line_start ||
      (scanner->command == SOFISTIK_UNKNOWN_ID && valid_symbols[IGNORED_TEXT])
    ) {
      if (strcmp(word, "APPLY") == 0 || strcmp(word, "SYS") == 0) {
        reset_context(scanner);
      }
      *reserved_root_word = true;
      return false;
    }
  }

  if (is_reserved_statement_word(word)) {
    if (valid_symbols[IGNORED_TEXT]) {
      *reserved_root_word = true;
    }
    if (
      valid_symbols[COMMAND_NAME] || valid_symbols[INVALID_COMMAND] ||
      valid_symbols[IGNORED_TEXT]
    ) {
      return false;
    }
  }

  uint32_t item = valid_symbols[ITEM_NAME]
    ? find_item(scanner->command, word)
    : SOFISTIK_UNKNOWN_ID;

  if (valid_symbols[TABLE_START] && item != SOFISTIK_UNKNOWN_ID) {
    // The first item's end stays marked while looking ahead over the header.
    // Choose the table only when the entire record consists of schema items.
    return scan_item_name(scanner, lexer, valid_symbols, item);
  }

  if (
    (valid_symbols[COMMAND_NAME] || valid_symbols[INVALID_COMMAND]) &&
    !(valid_symbols[IGNORED_TEXT] && scanner->module == SOFISTIK_UNKNOWN_ID)
  ) {
    uint32_t command = find_command(scanner->module, word);
    if (command != SOFISTIK_UNKNOWN_ID && valid_symbols[COMMAND_NAME]) {
      scanner->command = command;
      scanner->table_variable_pending = false;
      scanner->in_legacy_text = is_legacy_text_start(command);
      lexer->result_symbol = COMMAND_NAME;
      return true;
    }
    if (
      valid_symbols[INVALID_COMMAND] &&
      scanner->text_state == OUTSIDE_TEXT &&
      valid_symbols[END_KEYWORD] &&
      scanner->module != SOFISTIK_UNKNOWN_ID &&
      !is_template_define(scanner) &&
      command == SOFISTIK_UNKNOWN_ID &&
      item == SOFISTIK_UNKNOWN_ID &&
      !is_text_value_command(scanner->command) &&
      !is_command_value(scanner->command, word) &&
      (is_global_command(word) ||
       (scanner->module < SOFISTIK_MODULE_COUNT &&
        strcmp(SOFISTIK_MODULES[scanner->module].name, "TEMPLATE") == 0 &&
        (!is_heading_command(scanner->command) ||
         lexer->get_column(lexer) == skipped_columns + strlen(word))))
    ) {
      reset_command(scanner);
      lexer->result_symbol = INVALID_COMMAND;
      return true;
    }
  }

  if (item != SOFISTIK_UNKNOWN_ID) {
    return scan_item_name(scanner, lexer, valid_symbols, item);
  }

  if (valid_symbols[VARIABLE_KEYWORD] && is_variable_keyword(word)) {
    if (valid_symbols[BARE_WORD] && !valid_symbols[COMMAND_NAME]) {
      // An implicit record may begin with a variable-looking value. Only a
      // following hash argument identifies a variable statement.
      while (
        lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
        lexer->lookahead == '\f'
      ) {
        lexer->advance(lexer, false);
      }
      if (lexer->lookahead != '#') {
        lexer->result_symbol = BARE_WORD;
        return true;
      }
    }
    lexer->result_symbol = VARIABLE_KEYWORD;
    return true;
  }

  if (
    valid_symbols[BARE_WORD] &&
    !(valid_symbols[COMMAND_NAME] && is_reserved_statement_word(word)) &&
    (!(scanner->module != SOFISTIK_UNKNOWN_ID &&
       scanner->command == SOFISTIK_UNKNOWN_ID && valid_symbols[COMMAND_NAME]) ||
     valid_symbols[IGNORED_TEXT] || is_template_define(scanner))
  ) {
    if (
      valid_symbols[IGNORED_TEXT] &&
      scanner->command == SOFISTIK_UNKNOWN_ID && !is_template_define(scanner)
    ) {
      extend_bare_with_attached_quote(lexer);
      if (
        scanner->module == SOFISTIK_UNKNOWN_ID &&
        remaining_line_needs_record(lexer)
      ) {
        lexer->result_symbol = BARE_WORD;
        return true;
      }
      return false;
    }
    extend_bare_with_attached_quote(lexer);
    lexer->result_symbol = BARE_WORD;
    return true;
  }
  return false;
}

static bool scan_dollar(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  bool at_line_start
) {
  bool can_terminate_input = valid_symbols[UNTERMINATED_INPUT_BLOCK];
  lexer->advance(lexer, false);

  if (lexer->lookahead == '(') {
    if (valid_symbols[TABLE_ROW_START]) {
      lexer->result_symbol = TABLE_ROW_START;
      return true;
    }
    return valid_symbols[DOLLAR_VARIABLE] &&
      scan_substitution_candidate(lexer, '$', 0) == SUBSTITUTION_COMPLETE &&
      emit_dollar_variable(lexer);
  }

  if (lexer->lookahead == '$') {
    lexer->advance(lexer, false);
    if (valid_symbols[CONTINUATION]) {
      consume_line(lexer);
      lexer->mark_end(lexer);
      // A marker on the final physical line has no following record to join.
      lexer->result_symbol = lexer->lookahead ? CONTINUATION : COMMENT;
      return true;
    }
    consume_line(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = COMMENT;
    return true;
  }

  if (
    at_line_start &&
    valid_symbols[BLOCK_KEYWORD] && ascii_equal(lexer->lookahead, 'B')
  ) {
    const char *block = "BLOCK";
    size_t index = 0;
    while (block[index] && ascii_equal(lexer->lookahead, block[index])) {
      lexer->advance(lexer, false);
      index++;
    }
    if (!block[index] && (lexer->lookahead == ' ' || lexer->lookahead == '\t')) {
      // Keep only $BLOCK in the keyword token. Look ahead over action+ID to
      // distinguish real legacy directives from ordinary dollar comments.
      lexer->mark_end(lexer);
      while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
        lexer->advance(lexer, false);
      }
      char action[4] = {0};
      for (size_t action_index = 0; action_index < 3; action_index++) {
        int32_t character = lexer->lookahead;
        if (character >= 'a' && character <= 'z') {
          character -= 'a' - 'A';
        }
        if (character < 'A' || character > 'Z') {
          break;
        }
        action[action_index] = (char)character;
        lexer->advance(lexer, false);
      }
      if (
        (strcmp(action, "BEG") == 0 || strcmp(action, "END") == 0 ||
         strcmp(action, "SET") == 0) &&
        lexer->lookahead >= '0' && lexer->lookahead <= '9'
      ) {
        do {
          lexer->advance(lexer, false);
        } while (lexer->lookahead >= '0' && lexer->lookahead <= '9');
        if (
          !lexer->lookahead || lexer->lookahead == '\r' ||
          lexer->lookahead == '\n' || lexer->lookahead == ' ' ||
          lexer->lookahead == '\t'
        ) {
          lexer->result_symbol = BLOCK_KEYWORD;
          return true;
        }
      }
    }
    consume_line(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = COMMENT;
    return true;
  }

  const char *prog = "PROG";
  const char *apply = "APPLY";
  size_t index = 0;
  bool could_be_prog = true;
  bool could_be_apply = true;

  while (lexer->lookahead && (could_be_prog || could_be_apply)) {
    if (could_be_prog) {
      could_be_prog = prog[index] && ascii_equal(lexer->lookahead, prog[index]);
    }
    if (could_be_apply) {
      could_be_apply = apply[index] && ascii_equal(lexer->lookahead, apply[index]);
    }
    if (!could_be_prog && !could_be_apply) {
      break;
    }
    lexer->advance(lexer, false);
    index++;

    if (could_be_prog && !prog[index] && is_root_directive_separator(lexer->lookahead)) {
      if (valid_symbols[COMMAND_END]) {
        lexer->result_symbol = COMMAND_END;
        return true;
      }
      if (can_terminate_input) {
        return emit_unterminated_input_block(scanner, lexer);
      }
      if (valid_symbols[DOLLAR_PROG]) {
        reset_context(scanner);
        lexer->mark_end(lexer);
        lexer->result_symbol = DOLLAR_PROG;
        return true;
      }
      could_be_prog = false;
    }
    if (could_be_apply && !apply[index] && is_root_directive_separator(lexer->lookahead)) {
      if (valid_symbols[COMMAND_END]) {
        lexer->result_symbol = COMMAND_END;
        return true;
      }
      if (can_terminate_input) {
        return emit_unterminated_input_block(scanner, lexer);
      }
      if (valid_symbols[DOLLAR_APPLY]) {
        reset_context(scanner);
        lexer->mark_end(lexer);
        lexer->result_symbol = DOLLAR_APPLY;
        return true;
      }
      could_be_apply = false;
    }
  }

  consume_line(lexer);
  lexer->mark_end(lexer);
  lexer->result_symbol = COMMENT;
  return true;
}

// The generator lookahead and expression lexer must agree on which spaces
// and parentheses belong to a unit, including grouped denominators.
static bool consume_expression_unit(TSLexer *lexer) {
  lexer->advance(lexer, false);
  if (lexer->lookahead == ']') return false;
  unsigned depth = 0;
  while (lexer->lookahead) {
    switch (lexer->lookahead) {
      case ']':
        if (depth) return false;
        lexer->advance(lexer, false);
        return true;
      case '(':
        depth++;
        break;
      case ')':
        if (!depth) return false;
        depth--;
        break;
      case '[': case '\r': case '\n': case ';': case '!':
      case '#': case '$': case '\'': case '"':
        return false;
    }
    lexer->advance(lexer, false);
  }
  return false;
}

static bool scan_sequence_generator_start(
  TSLexer *lexer,
  const bool *valid_symbols
) {
  if (lexer->lookahead != '(') {
    return false;
  }
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);

  unsigned component_count = 0;
  bool in_component = false;
  while (lexer->lookahead) {
    if (
      lexer->lookahead == '\r' || lexer->lookahead == '\n' ||
      lexer->lookahead == '!' || lexer->lookahead == ';'
    ) {
      if (valid_symbols[LITERAL_OPENING_PARENTHESIS]) {
        lexer->result_symbol = LITERAL_OPENING_PARENTHESIS;
        return true;
      }
      return false;
    }
    if (lexer->lookahead == ')') {
      if (in_component) {
        component_count++;
      }
      if (component_count < 2) {
        return false;
      }
      lexer->result_symbol = SEQUENCE_GENERATOR_START;
      return true;
    }
    if (
      lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
      lexer->lookahead == '\f'
    ) {
      if (in_component) {
        component_count++;
        in_component = false;
      }
      lexer->advance(lexer, false);
      continue;
    }
    if (lexer->lookahead == '(') {
      return false;
    }
    if (lexer->lookahead == '[') {
      if (!consume_expression_unit(lexer)) return false;
      in_component = true;
      continue;
    }
    if (lexer->lookahead == '#') {
      if (!scan_hash_variable_candidate(lexer)) {
        return false;
      }
      in_component = true;
      continue;
    }
    if (lexer->lookahead == '$') {
      lexer->advance(lexer, false);
      if (scan_substitution_candidate(lexer, '$', 0) != SUBSTITUTION_COMPLETE) {
        return false;
      }
      in_component = true;
      continue;
    }
    if (lexer->lookahead == '\'' || lexer->lookahead == '"') {
      int32_t quote = lexer->lookahead;
      if (!scan_string_candidate(lexer, quote)) {
        return false;
      }
      in_component = true;
      continue;
    }
    lexer->advance(lexer, false);
    in_component = true;
  }
  if (valid_symbols[LITERAL_OPENING_PARENTHESIS]) {
    lexer->result_symbol = LITERAL_OPENING_PARENTHESIS;
    return true;
  }
  return false;
}

static bool scan_generator_separator(TSLexer *lexer) {
  bool has_space = false;
  while (
    lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
    lexer->lookahead == '\f'
  ) {
    lexer->advance(lexer, false);
    has_space = true;
  }
  if (!has_space) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = GENERATOR_SEPARATOR;
  return true;
}

static bool scan_define_marker(
  Scanner *scanner,
  TSLexer *lexer,
  const bool *valid_symbols,
  const char *word
) {
  lexer->mark_end(lexer);
  bool template_module = scanner->module < SOFISTIK_MODULE_COUNT &&
    strcmp(SOFISTIK_MODULES[scanner->module].name, "TEMPLATE") == 0;
  if (valid_symbols[ENDDEF_KEYWORD] && strcmp(word, "ENDDEF") == 0) {
    if (template_module && scanner->template_define_depth > 0) {
      scanner->template_define_depth--;
      if (scanner->template_define_depth == 0) {
        reset_command(scanner);
        scanner->in_legacy_text = false;
      }
    }
    lexer->result_symbol = ENDDEF_KEYWORD;
    return true;
  }
  if (!valid_symbols[DEFINE_KEYWORD] || strcmp(word, "DEFINE") != 0) {
    return false;
  }
  if (template_module) {
    while (lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\f') {
      lexer->advance(lexer, false);
    }
    bool has_name = false;
    if (lexer->lookahead == '#') {
      lexer->advance(lexer, false);
    }
    if (is_schema_character(lexer->lookahead)) {
      has_name = true;
      do {
        lexer->advance(lexer, false);
      } while (is_schema_character(lexer->lookahead) || lexer->lookahead == '.' || lexer->lookahead == '-');
    }
    while (lexer->lookahead == ' ' || lexer->lookahead == '\t' || lexer->lookahead == '\f') {
      lexer->advance(lexer, false);
    }
    // Only a bare-name header starts a deferred body. Assignments and
    // same-line values define a scalar and leave command validation active.
    bool block = !lexer->lookahead || lexer->lookahead == '\r' ||
      lexer->lookahead == '\n' || lexer->lookahead == ';' || lexer->lookahead == '!';
    if (lexer->lookahead == '$') {
      lexer->advance(lexer, false);
      block = lexer->lookahead != '(';
    } else if (lexer->lookahead == '/') {
      lexer->advance(lexer, false);
      block = lexer->lookahead == '/';
    }
    if (has_name && block && scanner->template_define_depth < UINT32_MAX) {
      scanner->template_define_depth++;
    }
  }
  lexer->result_symbol = DEFINE_KEYWORD;
  return true;
}

static bool scan_preprocessor_literal(
  TSLexer *lexer,
  const bool *valid_symbols
) {
  bool has_content = false;
  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n' && lexer->lookahead != '!' &&
    lexer->lookahead != '#' && lexer->lookahead != '$' &&
    lexer->lookahead != '\'' && lexer->lookahead != '"'
  ) {
    if (lexer->lookahead == '/') {
      lexer->mark_end(lexer);
      lexer->advance(lexer, false);
      if (lexer->lookahead == '/') {
        if (!has_content) {
          if (!valid_symbols[COMMENT]) {
            return false;
          }
          lexer->advance(lexer, false);
          consume_line(lexer);
          lexer->mark_end(lexer);
          lexer->result_symbol = COMMENT;
          return true;
        }
        lexer->result_symbol = PREPROCESSOR_LITERAL;
        return true;
      }
      has_content = true;
      continue;
    }
    lexer->advance(lexer, false);
    has_content = true;
  }
  if (!has_content) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = PREPROCESSOR_LITERAL;
  return true;
}

static bool scan_preprocessor_recovery_value(TSLexer *lexer) {
  if (lexer->lookahead != '=') {
    return false;
  }
  lexer->advance(lexer, false);
  while (
    lexer->lookahead && lexer->lookahead != '\r' &&
    lexer->lookahead != '\n' && lexer->lookahead != '!' &&
    lexer->lookahead != '$'
  ) {
    lexer->advance(lexer, false);
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = PREPROCESSOR_RECOVERY_VALUE;
  return true;
}

static bool scan_text_start_open(Scanner *scanner, TSLexer *lexer) {
  if (lexer->lookahead != '<') {
    return false;
  }
  lexer->advance(lexer, false);

  const char *text = "TEXT";
  size_t index = 0;
  while (text[index] && ascii_equal(lexer->lookahead, text[index])) {
    lexer->advance(lexer, false);
    index++;
  }
  if (
    text[index] ||
    (lexer->lookahead != '>' && lexer->lookahead != ',' &&
     lexer->lookahead != ' ' && lexer->lookahead != '\t')
  ) {
    return false;
  }

  lexer->mark_end(lexer);
  scanner->text_state = IN_TEXT_HEADER;
  scanner->text_dollar_close_missing = false;
  lexer->result_symbol = TEXT_START_OPEN;
  return true;
}

static bool scan_text_start_close(Scanner *scanner, TSLexer *lexer) {
  if (lexer->lookahead != '>') {
    return false;
  }
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  scanner->text_state = IN_TEXT_BODY;
  lexer->result_symbol = TEXT_START_CLOSE;
  return true;
}

static bool scan_text_end(Scanner *scanner, TSLexer *lexer) {
  if (lexer->lookahead != '<') {
    return false;
  }
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  if (lexer->lookahead != '/' && lexer->lookahead != '\\') {
    lexer->result_symbol = TEXT_CONTENT;
    return true;
  }
  lexer->advance(lexer, false);

  const char *text = "TEXT";
  size_t index = 0;
  while (text[index] && ascii_equal(lexer->lookahead, text[index])) {
    lexer->advance(lexer, false);
    index++;
  }
  if (text[index] || lexer->lookahead != '>') {
    lexer->result_symbol = TEXT_CONTENT;
    return true;
  }
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  scanner->text_state = OUTSIDE_TEXT;
  scanner->text_dollar_close_missing = false;
  lexer->result_symbol = TEXT_END;
  return true;
}

static bool scan_text_fragment(Scanner *scanner, TSLexer *lexer) {
  int32_t marker = lexer->lookahead;
  if (marker != '#' && marker != '$' && marker != '\'' && marker != '"') {
    return false;
  }

  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  bool is_embedded_value = false;

  if (marker == '#') {
    if (
      (lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
      (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z') ||
      lexer->lookahead == '_'
    ) {
      is_embedded_value = true;
    } else if (lexer->lookahead >= '0' && lexer->lookahead <= '9') {
      is_embedded_value = true;
    }
  } else if (marker == '$') {
    if (lexer->lookahead == '(' && !scanner->text_dollar_close_missing) {
      if (scan_substitution_candidate(lexer, '$', 0) == SUBSTITUTION_COMPLETE) {
        return emit_dollar_variable(lexer);
      }
      if (lexer->lookahead != ')') {
        scanner->text_dollar_close_missing = true;
      }
    }
  } else {
    while (
      lexer->lookahead && lexer->lookahead != '\r' &&
      lexer->lookahead != '\n'
    ) {
      if (lexer->lookahead != marker) {
        lexer->advance(lexer, false);
        continue;
      }
      lexer->advance(lexer, false);
      if (lexer->lookahead == marker) {
        lexer->advance(lexer, false);
        continue;
      }
      is_embedded_value = true;
      break;
    }
  }

  if (is_embedded_value) {
    return false;
  }
  lexer->result_symbol = TEXT_FRAGMENT;
  return true;
}

static bool scan_text_content(Scanner *scanner, TSLexer *lexer) {
  bool has_content = false;
  bool previous_is_word = false;

  while (lexer->lookahead) {
    if (
      lexer->lookahead == '#' || lexer->lookahead == '$' ||
      ((lexer->lookahead == '\'' || lexer->lookahead == '"') &&
       !previous_is_word)
    ) {
      lexer->mark_end(lexer);
      if (!has_content) {
        return false;
      }
      lexer->result_symbol = TEXT_CONTENT;
      return true;
    }

    if (lexer->lookahead == '<') {
      lexer->mark_end(lexer);
      lexer->advance(lexer, false);
      if (lexer->lookahead == '/' || lexer->lookahead == '\\') {
        lexer->advance(lexer, false);
        const char *text = "TEXT";
        size_t index = 0;
        while (text[index] && ascii_equal(lexer->lookahead, text[index])) {
          lexer->advance(lexer, false);
          index++;
        }
        if (!text[index] && lexer->lookahead == '>') {
          if (!has_content) {
            return false;
          }
          lexer->result_symbol = TEXT_CONTENT;
          return true;
        }
      }
      has_content = true;
      previous_is_word = false;
      continue;
    }

    previous_is_word = is_schema_character(lexer->lookahead);
    if (lexer->lookahead == '\n' || lexer->lookahead == '\r') {
      scanner->text_dollar_close_missing = false;
    }
    lexer->advance(lexer, false);
    has_content = true;
  }

  if (!has_content) {
    return false;
  }
  lexer->mark_end(lexer);
  lexer->result_symbol = TEXT_CONTENT;
  return true;
}

static void write_u32(char *buffer, uint32_t value) {
  buffer[0] = (char)(value & 0xff);
  buffer[1] = (char)((value >> 8) & 0xff);
  buffer[2] = (char)((value >> 16) & 0xff);
  buffer[3] = (char)((value >> 24) & 0xff);
}

static uint32_t read_u32(const char *buffer) {
  return (uint32_t)(uint8_t)buffer[0] |
         ((uint32_t)(uint8_t)buffer[1] << 8) |
         ((uint32_t)(uint8_t)buffer[2] << 16) |
         ((uint32_t)(uint8_t)buffer[3] << 24);
}

void *tree_sitter_sofistik_external_scanner_create(void) {
  Scanner *scanner = calloc(1, sizeof(Scanner));
  reset_context(scanner);
#ifdef SOFISTIK_INITIAL_MODULE
  scanner->module = find_module(SOFISTIK_INITIAL_MODULE);
#endif
  return scanner;
}

bool tree_sitter_sofistik_external_scanner_scan(
  void *payload,
  TSLexer *lexer,
  const bool *valid_symbols
) {
  Scanner *scanner = payload;
  uint32_t table_indent_column = scanner->table_indent_column;
  scanner->table_indent_column = 0;

  // Tree-sitter marks every external token valid during error recovery. The
  // sentinel is never part of a successful production; checking the complete
  // set avoids confusing its ordinary always-valid state with recovery.
  bool all_symbols_valid = valid_symbols[ERROR_SENTINEL];
  for (unsigned index = 0; index < ERROR_SENTINEL; index++) {
    all_symbols_valid = all_symbols_valid && valid_symbols[index];
  }
  if (all_symbols_valid) {
    if (
      scanner->text_state == OUTSIDE_TEXT && lexer->lookahead == '<' &&
      valid_symbols[TEXT_START_OPEN]
    ) {
      return scan_text_start_open(scanner, lexer);
    }
    if (
      scanner->text_state == IN_TEXT_HEADER && lexer->lookahead == '>' &&
      valid_symbols[TEXT_START_CLOSE]
    ) {
      return scan_text_start_close(scanner, lexer);
    }
    if (scanner->text_state == IN_TEXT_BODY) {
      if (valid_symbols[TEXT_END] && lexer->lookahead == '<') {
        return scan_text_end(scanner, lexer);
      }
      if (
        lexer->lookahead == '#' &&
        (valid_symbols[HASH_VARIABLE_NAME] || valid_symbols[LITERAL_HASH])
      ) {
        return scan_hash_token(scanner, lexer, valid_symbols, true);
      }
      if (
        valid_symbols[TEXT_FRAGMENT] &&
        (lexer->lookahead == '#' || lexer->lookahead == '$' ||
         lexer->lookahead == '\'' || lexer->lookahead == '"')
      ) {
        return scan_text_fragment(scanner, lexer);
      }
      if (valid_symbols[TEXT_CONTENT]) {
        return scan_text_content(scanner, lexer);
      }
    }
    if (
      valid_symbols[PREPROCESSOR_RECOVERY_VALUE] &&
      scan_preprocessor_recovery_value(lexer)
    ) {
      return true;
    }
    return false;
  }

  if (valid_symbols[SINGLE_STRING_CONTENT]) {
    return scan_interpolated_string_content(
      lexer,
      '\'',
      SINGLE_STRING_CONTENT
    );
  }

  if (valid_symbols[DOUBLE_STRING_CONTENT]) {
    return scan_interpolated_string_content(
      lexer,
      '"',
      DOUBLE_STRING_CONTENT
    );
  }

  // Let each physical table row own its indentation so changed-range
  // comparison does not see it move between groups after an insertion.
  if (valid_symbols[TABLE_INDENT] && is_horizontal_space(lexer->lookahead) &&
      lexer->get_column(lexer) == 0) {
    do {
      lexer->advance(lexer, false);
    } while (is_horizontal_space(lexer->lookahead));
    // A numeric cell cannot start a command. Let the row-start token own
    // the indentation instead of retaining a second external scanner state.
    if (valid_symbols[TABLE_ROW_START] && is_ascii_digit(lexer->lookahead)) {
      lexer->mark_end(lexer);
      lexer->result_symbol = TABLE_ROW_START;
      return true;
    }
    scanner->table_indent_column = lexer->get_column(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = TABLE_INDENT;
    return true;
  }

  // SYS passes its entire physical command line to the shell: no CADINP
  // comments, separators, values or runtime #variables are interpreted here.
  // APPLY is also text with $() substitutions, but keeps CADINP comments.
  if (valid_symbols[SYS_COMMAND_FRAGMENT]) {
    return scan_root_command_fragment(lexer, valid_symbols, true);
  }
  if (valid_symbols[APPLY_ARGUMENT_FRAGMENT]) {
    return scan_root_command_fragment(lexer, valid_symbols, false);
  }


  if (
    scanner->text_state == OUTSIDE_TEXT && lexer->lookahead == '<' &&
    valid_symbols[TEXT_START_OPEN]
  ) {
    return scan_text_start_open(scanner, lexer);
  }

  if (
    scanner->text_state == IN_TEXT_HEADER && lexer->lookahead == '>' &&
    valid_symbols[TEXT_START_CLOSE]
  ) {
    return scan_text_start_close(scanner, lexer);
  }

  if (scanner->text_state == IN_TEXT_BODY) {
    if (valid_symbols[TEXT_END] && lexer->lookahead == '<') {
      return scan_text_end(scanner, lexer);
    }
    if (
      lexer->lookahead == '#' &&
      (valid_symbols[HASH_VARIABLE_NAME] || valid_symbols[LITERAL_HASH])
    ) {
      return scan_hash_token(scanner, lexer, valid_symbols, true);
    }
    if (
      valid_symbols[TEXT_FRAGMENT] &&
      (lexer->lookahead == '#' || lexer->lookahead == '$' ||
       lexer->lookahead == '\'' || lexer->lookahead == '"')
    ) {
      return scan_text_fragment(scanner, lexer);
    }
    if (valid_symbols[TEXT_CONTENT]) {
      return scan_text_content(scanner, lexer);
    }
  }

  if (valid_symbols[END_OF_FILE] && !lexer->lookahead) {
    lexer->result_symbol = END_OF_FILE;
    return true;
  }

  if (valid_symbols[COMMAND_END] && !lexer->lookahead) {
    lexer->result_symbol = COMMAND_END;
    return true;
  }

  if (valid_symbols[UNTERMINATED_INPUT_BLOCK] && !lexer->lookahead) {
    return emit_unterminated_input_block(scanner, lexer);
  }

  if (valid_symbols[EXPRESSION_UNIT] && lexer->lookahead == '[') {
    if (!consume_expression_unit(lexer)) return false;
    lexer->mark_end(lexer);
    lexer->result_symbol = EXPRESSION_UNIT;
    return true;
  }

  if (
    valid_symbols[GENERATOR_SEPARATOR] &&
    (lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
     lexer->lookahead == '\f')
  ) {
    return scan_generator_separator(lexer);
  }

  uint32_t skipped_columns = table_indent_column && lexer->get_column(lexer) == table_indent_column
    ? table_indent_column : 0;
  bool needs_line_start = valid_symbols[BARE_WORD] && valid_symbols[IGNORED_TEXT];
  bool at_line_start = needs_line_start && lexer->get_column(lexer) == skipped_columns;

  if (
    valid_symbols[UNTERMINATED_INPUT_BLOCK] || valid_symbols[COMMAND_END] ||
    valid_symbols[TABLE_ROW_START]
  ) {
    lexer->mark_end(lexer);
  }

  while (is_horizontal_space(lexer->lookahead)) {
    lexer->advance(lexer, true);
    skipped_columns++;
  }

  if (valid_symbols[TABLE_ROW_START]) {
    lexer->mark_end(lexer);
    if (is_ascii_digit(lexer->lookahead)) {
      lexer->result_symbol = TABLE_ROW_START;
      return true;
    }
  }
  if (valid_symbols[COMMAND_END]) {
    lexer->mark_end(lexer);
    if (lexer->lookahead == '<' || lexer->lookahead == '@') {
      if (scan_structured_command_end(lexer)) {
        lexer->result_symbol = COMMAND_END;
        return true;
      }
      if (valid_symbols[TABLE_ROW_START]) {
        lexer->result_symbol = TABLE_ROW_START;
        return true;
      }
      return false;
    }
  }

  if (valid_symbols[END_OF_FILE] && !lexer->lookahead) {
    lexer->result_symbol = END_OF_FILE;
    return true;
  }

  if (valid_symbols[COMMAND_END] && !lexer->lookahead) {
    lexer->result_symbol = COMMAND_END;
    return true;
  }

  if (valid_symbols[UNTERMINATED_INPUT_BLOCK] && !lexer->lookahead) {
    return emit_unterminated_input_block(scanner, lexer);
  }

  if (
    valid_symbols[TABLE_ROW_START] && lexer->lookahead &&
    lexer->lookahead != '\r' && lexer->lookahead != '\n' &&
    !is_schema_character(lexer->lookahead) &&
    lexer->lookahead != '#' && lexer->lookahead != '$' &&
    lexer->lookahead != '<' && lexer->lookahead != '@' &&
    lexer->lookahead != '!' && lexer->lookahead != '/' &&
    lexer->lookahead != '+' && lexer->lookahead != '-'
  ) {
    lexer->result_symbol = TABLE_ROW_START;
    return true;
  }

  if (
    scanner->text_state == OUTSIDE_TEXT && lexer->lookahead == '<' &&
    valid_symbols[TEXT_START_OPEN]
  ) {
    return scan_text_start_open(scanner, lexer);
  }

  if (valid_symbols[VALUE_SEPARATOR] && lexer->lookahead == ',') {
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    lexer->result_symbol = VALUE_SEPARATOR;
    return true;
  }

  if (
    (lexer->lookahead == '\'' || lexer->lookahead == '"') &&
    valid_symbols[IGNORED_TEXT] &&
    scanner->module != SOFISTIK_UNKNOWN_ID &&
    (!valid_symbols[BARE_WORD] || scanner->command == SOFISTIK_UNKNOWN_ID) &&
    !is_template_define(scanner)
  ) {
    consume_line(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = IGNORED_TEXT;
    return true;
  }

  if (lexer->lookahead == '\'' || lexer->lookahead == '"') {
    return scan_unterminated_string(lexer, valid_symbols);
  }

  if (
    lexer->lookahead == '#' &&
    (valid_symbols[HASH_VARIABLE_NAME] || valid_symbols[LITERAL_HASH] ||
     valid_symbols[DEFINE_KEYWORD] || valid_symbols[ENDDEF_KEYWORD] ||
     valid_symbols[TABLE_ROW_START])
  ) {
    return scan_hash_token(scanner, lexer, valid_symbols, false);
  }

  if (lexer->lookahead == '$') {
    return scan_dollar(
      scanner,
      lexer,
      valid_symbols,
      lexer->get_column(lexer) == skipped_columns
    );
  }

  if (
    (valid_symbols[SEQUENCE_GENERATOR_START] ||
     valid_symbols[LITERAL_OPENING_PARENTHESIS]) &&
    lexer->lookahead == '(' &&
    scan_sequence_generator_start(lexer, valid_symbols)
  ) {
    return true;
  }

  if (
    valid_symbols[PREPROCESSOR_LITERAL] &&
    scan_preprocessor_literal(lexer, valid_symbols)
  ) {
    return true;
  }

  if (valid_symbols[COMMENT] && lexer->lookahead == '!') {
    consume_line(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = COMMENT;
    return true;
  }

  if (valid_symbols[COMMENT] && lexer->lookahead == '/') {
    return scan_slash_comment(lexer, valid_symbols);
  }

  int32_t initial_lookahead = lexer->lookahead;
  bool has_ignored_text_start =
    lexer->lookahead && lexer->lookahead != '\r' && lexer->lookahead != '\n';
  bool reserved_root_word = false;
  bool defer_to_internal_lexer =
    valid_symbols[BARE_WORD] && valid_symbols[IGNORED_TEXT] &&
    scanner->command != SOFISTIK_UNKNOWN_ID &&
    is_internal_value_start(initial_lookahead);
  if (
    scan_non_word_bare(
      scanner,
      lexer,
      valid_symbols,
      &reserved_root_word,
      &defer_to_internal_lexer,
      skipped_columns
    )
  ) {
    return true;
  }
  if (scan_word(
        scanner,
        lexer,
        valid_symbols,
        &reserved_root_word,
        &defer_to_internal_lexer,
        at_line_start,
        needs_line_start,
        skipped_columns
      )) {
    return true;
  }
  if (valid_symbols[TABLE_ROW_START] && has_ignored_text_start && !reserved_root_word) {
    lexer->result_symbol = TABLE_ROW_START;
    return true;
  }
  if (
    valid_symbols[IGNORED_TEXT] && has_ignored_text_start &&
    !reserved_root_word && !defer_to_internal_lexer &&
    initial_lookahead != '#' &&
    initial_lookahead != '<' && initial_lookahead != '@'
  ) {
    consume_line(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = IGNORED_TEXT;
    return true;
  }
  return false;
}

unsigned tree_sitter_sofistik_external_scanner_serialize(
  void *payload,
  char *buffer
) {
  Scanner *scanner = payload;
  write_u32(buffer, scanner->module);
  write_u32(buffer + 4, scanner->command);
  buffer[8] = (char)scanner->text_state;
  buffer[9] = scanner->after_missing_end ? 1 : 0;
  buffer[10] = scanner->in_legacy_text ? 1 : 0;
  write_u32(buffer + 11, scanner->template_define_depth);
  buffer[15] = scanner->text_dollar_close_missing ? 1 : 0;
  buffer[16] = scanner->table_variable_pending ? 1 : 0;
  if (scanner->table_indent_column) {
    write_u32(buffer + 17, scanner->table_indent_column);
    return 21;
  }
  return 17;
}

void tree_sitter_sofistik_external_scanner_deserialize(
  void *payload,
  const char *buffer,
  unsigned length
) {
  Scanner *scanner = payload;
  reset_context(scanner);
  scanner->table_indent_column = 0;
  scanner->text_state = OUTSIDE_TEXT;
#ifdef SOFISTIK_INITIAL_MODULE
  if (length == 0) {
    scanner->module = find_module(SOFISTIK_INITIAL_MODULE);
  }
#endif
  if (length < 9) {
    return;
  }
  scanner->module = read_u32(buffer);
  scanner->command = read_u32(buffer + 4);
  scanner->text_state = (uint8_t)buffer[8];
  scanner->after_missing_end = length >= 10 && buffer[9] != 0;
  scanner->in_legacy_text = length >= 11 && buffer[10] != 0;
  scanner->template_define_depth = length >= 15 ? read_u32(buffer + 11) : 0;
  scanner->text_dollar_close_missing = length >= 16 && buffer[15] != 0;
  scanner->table_variable_pending = length >= 17 && buffer[16] != 0;
  scanner->table_indent_column = length >= 21 ? read_u32(buffer + 17) : 0;
  if (scanner->module >= SOFISTIK_MODULE_COUNT) {
    scanner->module = SOFISTIK_UNKNOWN_ID;
  }
  if (scanner->command >= SOFISTIK_COMMAND_COUNT) {
    scanner->command = SOFISTIK_UNKNOWN_ID;
  }
  if (scanner->text_state > IN_TEXT_BODY) {
    scanner->text_state = OUTSIDE_TEXT;
  }
}

void tree_sitter_sofistik_external_scanner_destroy(void *payload) {
  free(payload);
}
