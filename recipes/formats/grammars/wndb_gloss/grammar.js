// WordNet 3.0 synset gloss (wndb.5WN): definition followed by zero or more
// semicolon- or colon-delimited quoted example sentences with optional dash-
// prefixed source attributions. Every input byte is covered for byte-exact
// recomposition while separating definitions from examples cleanly.
module.exports = grammar({
  name: 'wndb_gloss',
  extras: $ => [],
  externals: $ => [
    $.definition,
    $._example_sep,
    $.example,
    $.attribution,
    $._tail
  ],
  rules: {
    document: $ => seq(
      optional($.definition),
      repeat($._example_entry),
      optional($._tail)
    ),
    _example_entry: $ => seq(
      $._example_sep,
      '"',
      $.example,
      '"',
      optional($.attribution)
    )
  }
});
