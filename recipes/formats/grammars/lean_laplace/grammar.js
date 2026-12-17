// Structural Lean 4 grammar for Laplace. This indexes source syntax. Only
// Lean elaboration and kernel checking can establish proof dependencies.
// Extracts imports, namespaces, sections, doc comments, top-level
// declarations (theorem/lemma/def/abbrev/structure/class/inductive/instance/
// axiom/opaque/example), their names, signatures, bodies, delimited terms,
// and sorry occurrences.

const IDENT = /(?:«[^»\r\n]+»|[\p{L}_][\p{L}\p{N}_'!?ₐ-ₜᵢᵣᵤᵥ₀-₉⁰¹²³⁴⁵⁶⁷⁸⁹]*)/u;

module.exports = grammar({
  name: 'lean_laplace',

  extras: $ => [
    /\s+/,
    $.line_comment,
    $.block_comment,
  ],

  word: $ => $.identifier,

  // A doc comment can introduce the next constructor or the next command.
  conflicts: $ => [[$._signature_parts], [$.inductive_declaration]],

  rules: {
    source_file: $ => repeat($._top_item),

    line_comment: $ => seq('--',
      alias(token.immediate(/[^\r\n]*/), $.comment_text)),
    doc_comment: $ => seq(choice('/--', '/-!'), repeat($._comment_part), '-/'),
    block_comment: $ => seq('/-', repeat($._comment_part), '-/'),
    // A nested block has its own extent. Keep ordinary runs (including
    // hyphenated words and URLs) together for the recipe's text reader.
    _comment_part: $ => choice($.doc_comment, $.block_comment, $.comment_text),
    comment_text: _ => token.immediate(choice(/(?:[^\/-]|-+[^\/-]|\/+[^\/-])+/, '-', '/')),

    _top_item: $ => choice(
      $.doc_comment,
      $.module_declaration,
      $.namespace_declaration,
      $.end_declaration,
      $.modifier,
      $.import_declaration,
      $.section_declaration,
      $.theorem_declaration,
      $.def_declaration,
      $.structure_declaration,
      $.inductive_declaration,
      $.instance_declaration,
      $.axiom_declaration,
      $.example_declaration,
      $.command_item,
      $._body_token,
    ),

    attribute_block: $ => seq(
      '@[',
      repeat($._attr_token),
      ']'
    ),

    _attr_token: $ => choice(
      $.doc_comment,
      $.interpolated_string,
      $.string_literal,
      $.char_literal,
      $.qualified_identifier,
      $.identifier,
      $.number_literal,
      seq('[', repeat($._attr_token), ']'),
      token(/[^\s\[\]"']+/)
    ),

    modifier: $ => choice(
      $.attribute_block,
      'private',
      'protected',
      'public',
      'noncomputable',
      'unsafe',
      'partial',
      'scoped',
      'local',
      'meta',
    ),

    module_declaration: _ => 'module',

    import_declaration: $ => prec.right(seq(
      'import',
      optional('all'),
      field('name', choice($.qualified_identifier, $.identifier))
    )),

    namespace_declaration: $ => prec.right(seq(
      'namespace',
      field('name', choice($.qualified_identifier, $.identifier))
    )),

    section_declaration: $ => prec.right(seq(
      'section',
      optional(field('name', choice($.qualified_identifier, $.identifier)))
    )),

    end_declaration: $ => prec.right(seq(
      'end',
      optional(field('name', choice($.qualified_identifier, $.identifier)))
    )),

    theorem_declaration: $ => prec.right(seq(
      choice('theorem', 'lemma'),
      field('name', choice($.qualified_identifier, $.identifier)),
      optional(field('signature', $.signature)),
      optional(field('body', $.implementation))
    )),

    def_declaration: $ => prec.right(seq(
      choice('def', 'abbrev', 'opaque'),
      field('name', choice($.qualified_identifier, $.identifier)),
      optional(field('signature', $.signature)),
      optional(field('body', $.implementation))
    )),

    structure_declaration: $ => prec.right(seq(
      choice('structure', 'class'),
      field('name', choice($.qualified_identifier, $.identifier)),
      optional(field('signature', $.signature)),
      optional(field('body', $.implementation))
    )),

    inductive_declaration: $ => seq(
      'inductive',
      field('name', choice($.qualified_identifier, $.identifier)),
      optional(field('signature', alias($.inductive_signature, $.signature))),
      optional(choice('where', ':=')),
      repeat($.constructor_declaration)
    ),
    inductive_signature: $ => prec.right(repeat1($._term_token)),
    constructor_declaration: $ => prec.right(seq(
      optional($.doc_comment),
      '|',
      field('constructor', choice($.qualified_identifier, $.identifier)),
      repeat($._term_token)
    )),

    instance_declaration: $ => prec.right(choice(
      seq(
        'instance',
        field('name', choice($.qualified_identifier, $.identifier)),
        optional(field('signature', $.signature)),
        optional(field('body', $.implementation))
      ),
      seq(
        'instance',
        field('signature', $.anonymous_signature),
        optional(field('body', $.implementation))
      )
    )),

    anonymous_signature: $ => prec.right(seq(
      choice($.delimited, $.symbol, $.string_literal, $.char_literal, $.number_literal, $.sorry),
      optional($._signature_parts)
    )),

    axiom_declaration: $ => prec.right(seq(
      'axiom',
      field('name', choice($.qualified_identifier, $.identifier)),
      optional(field('signature', $.signature))
    )),

    example_declaration: $ => prec.right(seq(
      'example',
      optional(field('signature', $.signature)),
      optional(field('body', $.implementation))
    )),

    command_item: $ => prec.right(seq(
      choice(
        'open', 'variable', 'universe', 'omit', 'include', 'attribute',
        'notation', 'macro', 'macro_rules', 'syntax', 'elab', 'elab_rules',
        'set_option', 'export', 'deriving', 'initialize', 'declare_syntax_cat',
        '#check', '#print', '#eval', '#reduce', '#guard_msgs'
      ),
      repeat($._body_token)
    )),

    signature: $ => $._signature_parts,
    _signature_parts: $ => seq($._terms, repeat($._bar_terms)),
    _bar_terms: $ => prec.right(seq('|', optional($._terms))),
    _terms: $ => prec.right(repeat1($._term_token)),

    // A declaration by equations starts its body at the pattern bar.
    // A vertical bar in a type can instead open an absolute value.
    implementation: $ => prec.right(seq(
      choice(':=', 'where', $.equation_head),
      repeat($._body_token)
    )),
    // Keep this vocabulary narrower than arbitrary terms. In particular a
    // candidate pattern cannot cross := to reach a lambda in the proof.
    equation_head: $ => prec.dynamic(1, seq(
      repeat1(seq('|', repeat1($._pattern_token))), '=>'
    )),
    _pattern_token: $ => choice(
      $.delimited, $._projection, $.qualified_identifier, $.identifier,
      $.number_literal, $.interpolated_string, $.string_literal, $.char_literal, ',', '@', '+', '-', '::'
    ),

    // Keep the delimiters and their interior on separate paths so an
    // expression can recur inside different enclosing forms. Within a group,
    // := may supply a default or a named argument, not the declaration body.
    // These nodes imply neither binder scope nor notation precedence.
    delimited: $ => choice(
      ...[['(', ')'], ['[', ']'], ['{', '}'], ['⦃', '⦄'], ['⟨', '⟩'],
          ['⟦', '⟧'], ['⟪', '⟫']].map(([open, close]) =>
        seq(open, optional($.group_contents), close))
    ),
    group_contents: $ => repeat1($._body_token),

    _term_token: $ => choice(
      $.delimited,
      $._projection,
      $.sorry,
      $.interpolated_string,
      $.string_literal,
      $.char_literal,
      $.number_literal,
      $.qualified_identifier,
      $.identifier,
      $.symbol,
    ),

    _body_token: $ => choice(
      $.delimited,
      $._projection,
      $.sorry,
      $.interpolated_string,
      $.string_literal,
      $.char_literal,
      $.number_literal,
      $.qualified_identifier,
      $.identifier,
      ':=',
      'where',
      $.symbol,
    ),

    sorry: _ => 'sorry',

    // A projection can use a keyword as its field: (genericPoint_spec X).def.
    // Keep the dot and the reference as separate syntax children. Whitespace
    // ends the projection, so a subsequent declaration retains its keyword.
    _projection: $ => prec.right(seq(
      alias('.', $.symbol),
      optional(choice(
        alias(token.immediate(prec(2, seq(IDENT, repeat1(seq('.', IDENT))))), $.qualified_identifier),
        alias(token.immediate(prec(2, IDENT)), $.identifier),
      )),
    )),

    qualified_identifier: _ => token(prec(1, seq(IDENT, repeat1(seq('.', IDENT))))),
    identifier: _ => IDENT,

    number_literal: _ => token(choice(
      /0[xX][0-9a-fA-F_]+/,
      /0[bB][01_]+/,
      /0[oO][0-7_]+/,
      /[0-9][0-9_]*(?:\.[0-9_]+)?(?:[eE][+-]?[0-9_]+)?/
    )),

    interpolated_string: $ => seq(
      token(prec(2, /[A-Za-z_][A-Za-z0-9_]*!"/)),
      repeat(choice(
        token.immediate(/(?:[^"\\{]|\\[\s\S])+/),
        seq(token.immediate('{'), optional($.group_contents), '}'),
      )),
      token.immediate('"'),
    ),

    string_literal: _ => token(/"(?:[^"\\]|\\[\s\S])*"/),
    char_literal: _ => token(prec(1, /'(?:[^'\\\r\n]|\\(?:u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2}|.))'/)),

    // Fallback for any Lean/Mathlib operator, delimiter, or Unicode math symbol
    symbol: _ => token(prec(-1, /[^\s]/)),
  }
});
