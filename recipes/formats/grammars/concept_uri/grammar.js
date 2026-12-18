// ConceptNet concept IRIs; the optional qualifier retains its complete
// source notation. Non-WordNet 4th segments (e.g. ConceptNet 5.7 Wiktionary
// outlier `/c/el/αναδασωτεοσ/q`) are retained losslessly as qualifiers rather
// than failing or inventing a WordNet POS. URL endpoints remain packaging for
// ExternalURL records.
module.exports = grammar({
  name: 'concept_uri',
  extras: $ => [],
  rules: {
    document: $ => choice($.concept, $.external),
    concept: $ => seq('/c/', $.lexicalization,
      optional(choice(
        seq('/', $.pos, optional(seq('/', $.qualifier))),
        seq('/', alias($.non_wn_qualifier, $.qualifier))
      ))),
    lexicalization: $ => seq($.language, '/', $.lemma),
    language: $ => /[a-zA-Z][a-zA-Z0-9_-]*/,
    lemma: $ => /[^\/\t\r\n]+/,
    pos: $ => /[nvasr]/,
    qualifier: $ => /[^\t\r\n]+/,
    non_wn_qualifier: $ => /[^nvasr\/\t\r\n][^\t\r\n]*|[nvasr][^\/\t\r\n][^\t\r\n]*/,
    external: $ => /https?:\/\/[^\t\r\n]+/
  }
});
