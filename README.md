# Laplace-Engine

Documentation: [Laplace-Wiki — Engine & CLI Reference](https://github.com/SaltyPatron/Laplace-Wiki/blob/main/Reference/CLI.md).

## Reading stored source

```text
laplace render-source [--first N] [--last N] [--window N] SOURCE_ID
```

Read a source collection with pathname and filename metadata. Each JSON line carries a one-based ordinal, path components, file ID, content ID, syntax ID and packaging flag. The original payload is in `text` for UTF-8 inputs or `hex` for PDF packaging. The ordinal range is inclusive. The window controls reader cache lifetime between files. It defaults to 256 files. The renderer uses the retained packaging branch for Lean and LaTeX. Its input is a stored source trunk, including one awaiting witness publication. Successful rendering establishes no claim about witness registration.

## Inspecting recipe products before publication

```text
laplace ingest --no-load --trunks --entities example.lean
laplace ingest --no-load --trunks --claims-tsv example.tex
```

With both `--trunks` and `--entities`, each tab-separated `path` line gives the parent ID, physicality tier and ordered `childID*run` vertices. Start at the content trunk and follow those IDs. Identical rendered text can have different children. A path in the batch can also belong to file metadata or the source syntax, so check reachability from the intended root.

For recipes with `retain syntax`, an explicit group capture reuses its parsed subtree. The fallback capture supplies the surface of unhandled records. The syntax branch keeps inter-record gaps and delimiters. A trimmed text leaf contributes its original padding and the clean text as separate constituents. Adjacent leaves selected by the same `text … join` rule use one UAX #29 reading of their original span, including internal separators. A different child ends that run. Embedded grammar rules use the existing format injection path.

The Lean and LaTeX formats select comment text this way. Lean comment fields also enter the Markdown inline grammar. Its `latex_block` nodes go to the LaTeX format. The comment remains a UAX #29 text product even when it contains multiple formulas. A formula claim links that comment to the selected notation. Two uses in one comment can share one claim with two positions in the record.

A Markdown block can select another grammar by its fence language. In the manuscript README, shell commands expose command names without running them. BibTeX entries expose keys, authors, titles and years. Their publication fields pass through the LaTeX grammar, including hyperlink destinations. A heading or caption can contain a formula or a reference. A bibliography item retains its written key separately from its optional display label.

The Lake configuration and manifest readers preserve their TOML and JSON syntax. A requirement and a dependency resolution have their own subjects, even when the package spelling is identical. Match requested revisions against the manifest before inferring which version the project selected.

The PDF recipe uses PDFium for its text layer. Ordered page text enters the same UAX #29 reader. A PDFium discretionary hyphen becomes U+00AD in the text product. A font mapping warning identifies its page, position and fallback. Page text gives no assurance of mathematical equivalence to the manuscript. A page without extractable text fails explicitly. Original file bytes are retained through the existing media scalar codec and compared on reassembly. The codec loads PDFium from the grammar directory or the library selected by LAPLACE_PDFIUM.

Lean identifiers in a body remain syntax occurrences. Neither occurrence nor proximity establishes a resolved declaration dependency. LaTeX label references record the written key even when no definition is available.

## Arithmetic on a stored formula

```text
laplace math --source-id SOURCE --dictionary-id DICTIONARY --notation-id NOTATION CLAIM [q=3 ...]
```

Supply the three published witness IDs and an attested LaTeX formula claim ID. Use `-` for newline-separated claim IDs on standard input. Each JSON receipt gives the source, expression, bindings, ordered operation trace and supporting claims on success. The exit code is 3 if any formula abstains, 2 for invalid command input. An unsupported result is null. No computation writes testimony.

The scalar grammar accepts delimited expressions, parentheses, fractions, finite decimal and integer literals, arithmetic, integral powers, real square roots of rationals and a single comparison. Use braces for multi-token exponents and explicit grouping for denominators. A binding names one letter with an optional literal subscript. Supply the exact spelling, e.g. `x_i=3` or `x_{12}=-4/5`. After the source and operators are authorized, `missingBindings` lists unbound names once in occurrence order. A subscript is part of a name. It does not bind an index variable.

An exact scalar can contain one square-free radical. `1+1/\sqrt2` yields `1+1/2*sqrt(2)`. In each step the numerator and denominator describe the rational part. The optional `radical` object supplies the additional coefficient and radicand. The OpenMath root instruction cites its radicand and degree in that order. Mixed quadratic fields and nested irrational roots abstain. Numerators, positive denominators and radicands are bounded by 2^63 − 1, including intermediate values. Non-square numerator and denominator inputs to root are each limited to 32 bits. Unsupported control sequences, unused bindings and out-of-range operations fail explicitly. Each formula has limits of 65,536 input bytes, 4,096 nodes and 96 nested groups.
