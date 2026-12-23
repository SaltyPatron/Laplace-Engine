// Roget's Thesaurus of English Words and Phrases (Project Gutenberg eBook #10681). The text is classed in Classes and
// Sections (capitals), with numbered subsections ("1. BEING, IN THE ABSTRACT") and, under them, numbered heads: "1.
// Existence — N. existence, being, entity, ens [Lat.], ...". A head's synonyms are grouped by part of speech, each
// group begun by its label (N. V. Adj. Adv. Phr. Int.) and made of words and phrases parted by commas and semicolons,
// across wrapped lines, with editorial brackets ([Lat.], [Uninterrupted sequence.]), braces ({opp. 78}), references
// (&c adj., &c 494) and daggers.
//
// The lexer takes the longest token that matches. A word segment may not begin where a label does ("V. ", "Adj. "):
// it begins with a lower-case letter, a space or mark, or a capital with three or more lower-case letters after it.
// Wrapped multi-line phrases join across single newlines via `item -> word` while stopping at blank lines,
// indented paragraph starts, punctuation separators, brackets, braces, references, and POS labels.
module.exports = grammar({
  name: 'roget',
  extras: $ => [],
  rules: {
    document: $ => seq(repeat($.front), $.start, repeat(choice($.blank, $.heading, $.subsection, $.head)), $.end, repeat($.back)),
    front: $ => token(prec(-1, /[^\r\n]*\r?\n/)),
    start: $ => token(prec(1, /\*\*\* START[^\r\n]*\r?\n/)),
    end: $ => token(prec(1, /\*\*\* END[^\r\n]*\r?\n/)),
    back: $ => /[^\r\n]*\r?\n/,
    blank: $ => /[ \t]*\r?\n/,
    // CLASS I, SECTION II., a class's or section's title, a subsection's group of heads ("Internal conditions"): a line
    // that begins with a letter or a mark, not a digit or a space.
    heading: $ => /[^0-9*\r\n \t][^\r\n]*\r?\n/,
    subsection: $ => seq($.number, $.title, choice($._break, $._nl)),
    head: $ => seq(
      $.number,
      repeat(seq(/[ \t]+/, choice($.bracket, $.brace), optional($._stop), optional($._nl))),
      $.title,
      repeat(seq(optional(/[ \t]+/), choice($.bracket, $.brace), optional($._stop))),
      $._dash,
      repeat1($.group),
      $._break
    ),
    number: $ => /[0-9]+[a-z]?\.?/,
    title: $ => /[ \t]*[^\u2014\r\n \t\[\{]([^\u2014\r\n\[\{]|\r?\n[^\u2014\r\n\[\{])*/,
    _dash: $ => /([ \t]+|\r?\n)?\u2014( |\r?\n)?/,
    group: $ => seq(
      choice($.label, alias($.label_bare, $.label)),
      repeat(choice($.item, $.bracket, $.brace, $.reference, $.paren_ref, $.bare_num, $._dagger, $._stop, $._sep, $._sp, $._indent, $._nl, $.other))
    ),
    // A word or phrase of a group, joined across line wraps, the thing the head holds.
    item: $ => $.word,
    word: $ => seq($._word_seg, repeat($._wrap_word)),
    label: $ => /(N|V|Adj|Adv|Phr|Int)\. /,
    label_bare: $ => /(N|V|Adj|Adv|Phr|Int)\./,
    _word_seg: $ => /([^A-Z0-9 \t.,;\r\n&\[\{\(\)\u2020]|[A-Z][a-z][a-z][a-z]+|[A-Z][a-z]?[a-z]?[^a-z.,;\r\n&\[\{\(\)\u2020])([^,;\r\n&\[\{\(\u2020]*[^.,;\r\n&\[\{\(\u2020])?/,
    // Continuation of a wrapped phrase at column 0 (single newline followed by a non-space, non-label word).
    _wrap_word: $ => /\r?\n([^A-Z0-9 \t.,;\r\n&\[\{\(\)\u2020]|[A-Z][a-z][a-z][a-z]+|[A-Z][a-z]?[a-z]?[^a-z.,;\r\n&\[\{\(\)\u2020])([^,;\r\n&\[\{\(\u2020]*[^.,;\r\n&\[\{\(\u2020])?/,
    // The full stop that ends a list is the thesaurus's punctuation, not part of the last word.
    _stop: $ => /\./,
    bracket: $ => /\[([^\]\r\n]|\r?\n[^\]\r\n])*\]/,
    brace: $ => /\{([^\}\r\n]|\r?\n[^\}\r\n])*\}/,
    reference: $ => /&c([^,;\r\n]|\r?\n[ \t]*([0-9]+[a-z]?|\([^)\r\n]*\)([ \t]+[0-9]+[a-z]?)?))*/,
    paren_ref: $ => /\([^)\r\n]*\)([ \t]+[0-9]+[a-z]?)?/,
    bare_num: $ => /[0-9]+[a-z]?/,
    _dagger: $ => '\u2020',
    _sep: $ => /[,;]/,
    _sp: $ => /[ \t]+/,
    _indent: $ => /\r?\n[ \t]+/,
    _nl: $ => /\r?\n/,
    _break: $ => /\r?\n\r?\n/,
    other: $ => token(prec(-1, /[^\r\n]/))
  }
});
