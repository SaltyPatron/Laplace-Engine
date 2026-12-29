"""Exercise the real CLI and independently inspect its evidence in a populated DB.

Usage: python tests/live-forward-evidence.py ENGINE CONNINFO OUTPUT_DIR PROMPT ...
       python tests/live-forward-evidence.py --salience ENGINE CONNINFO PROMPT ...
       python tests/live-forward-evidence.py --ordered-receipt RECEIPT.jsonl -d CONNINFO
       python tests/live-forward-evidence.py --gloss --engine ENGINE -d CONNINFO
       python tests/live-forward-evidence.py --geonames WITNESS --engine ENGINE -d CONNINFO
       python tests/live-forward-evidence.py --subtags WITNESS --engine ENGINE -d CONNINFO
Use libpq authentication outside CONNINFO. Requires auto_explain preloaded and
permission to set its session parameters except in --salience and --ordered-receipt modes.
Traces contain the supplied prompts.
"""
from functools import cache
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def run(args, options="", sql=None):
    env = dict(os.environ, PGCLIENTENCODING="UTF8",
               PGOPTIONS="-c default_transaction_read_only=on " + options)
    result = subprocess.run(args, env=env, input=sql, capture_output=True,
                            encoding="utf-8", timeout=90)
    if result.returncode:
        raise RuntimeError(result.stderr or result.stdout)
    return result


def sql_ids(keys):
    if any(not re.fullmatch("[0-9a-f]{32}", k) for k in keys):
        raise ValueError("Invalid handle in evidence or firmware")
    return "'{" + ",".join(keys) + "}'::blake3[]"


@cache
def firmware(engine):
    return json.loads(run([engine, "firmware", "--json"]).stdout)


def salience_operator(policy, roles):
    ids = "ARRAY(SELECT id FROM segments ORDER BY pos)"
    if any(r.get("normalization") == "unary" for r in roles):
        if (len(roles) != 1 or not policy["standalone_readings"] or not policy["loss_windows"]
                or "alternative_id" in roles[0] or roles[0]["loss_contrast"] is not None):
            raise ValueError("Invalid unary normalization")
        return f"laplace_salience_df({ids})", "NULL"
    args = [ids, "NULL::blake3[]", sql_ids(policy["loss_excluded_ids"]),
            json.dumps(policy["loss_claim_endpoints"])]
    if policy["loss_windows"]:
        sentences = [r["sentence"] for r in roles]
        if (any(type(s) is not int or s < 0 for s in sentences)
                or sentences != sorted(sentences)):
            raise ValueError("Invalid sentence ordinals")
        args.extend(["ARRAY" + str(sentences) + "::integer[]", json.dumps(policy["loss_inline_windows"])])
    return "laplace_prompt_salience(" + ",".join(args) + ")", "s.loss_contrast"


def check_salience(engine, conn, prompt, events):
    """Derive positions from the original UTF-8, independently of the CLI's keys."""
    resolution, = (e for e in events if e["event"] == "resolve")
    if resolution["scoped"]:
        raise ValueError("An unscoped reference cannot validate a scoped receipt")
    policy = firmware(engine)
    if resolution["firmware_id"] != policy["firmware_id"] or resolution["fan"] != policy["fan"]:
        raise ValueError("Installed firmware differs from receipt")
    roles = resolution["roles"]
    operator, contrast = salience_operator(policy, roles)
    raw = prompt.encode("utf-8")
    sql = f"""
    WITH segments AS (
      SELECT row_number() OVER (ORDER BY i) AS pos, segment, id
      FROM laplace_segments(convert_from(decode('{raw.hex()}','hex'),'UTF8'))
    )
    SELECT json_build_object('id',s.id::text,'segment',p.segment,'df',s.df,
        'info_bits',s.info_bits,'span_lift',s.span_lift,
        'loss_contrast',{contrast},'salience',s.salience)
    FROM {operator} s
    JOIN segments p ON p.pos=s.ord AND p.id=s.id ORDER BY s.ord;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn],
                 "-c extra_float_digits=3", sql)
    expected = [json.loads(line) for line in result.stdout.splitlines()]
    if not expected or "".join(row["segment"] for row in expected) != prompt:
        raise ValueError("Server segment readback did not reconstruct the prompt")
    if len(roles) != len(expected):
        raise ValueError(f"Expected {len(expected)} occurrences, received {len(roles)}")
    offset = 0
    errors = []
    for i, (role, row) in enumerate(zip(roles, expected)):
        length = len(row["segment"].encode("utf-8"))
        target = dict(index=i, offset=offset, length=length, id=row["id"],
                      tier=int(len(row["segment"]) > 1),
                      span_lift=row["span_lift"], loss_contrast=row["loss_contrast"])
        # Missing entities retain their unknown obligation. Separators have
        # zero weight and no role, even when their index posting is large.
        if row["df"] or role.get("alternative_id") or row["salience"] == 0:
            target["salience"] = row["salience"]
        target["exact_df"] = row["df"] if row["salience"] > 0 else 0
        if row["salience"] > 0:
            target["info_bits"] = row["info_bits"]
        for key, value in target.items():
            if role.get(key) != value:
                errors.append(f"occurrence {i} {key}: expected {value}, received {role.get(key)}")
        offset += length
    errors.extend(check_parents(conn, resolution))
    if any(e.get("op") == "COUPLE" and e["execute"] for e in events):
        errors.extend(check_windows(conn, resolution, policy, expected))
        errors.extend(check_postings(conn, resolution, policy))
    return errors


def check_windows(conn, resolution, policy, segments):
    """Nominate every in-sentence width from server segments, including absent receipt entries."""
    if not policy["multi_tier"]:
        return []
    roles = resolution["roles"]
    words = [i for i, s in enumerate(segments) if s["salience"] > 0]
    candidates = []
    for i, begin in enumerate(words):
        for last in words[i+1:i+policy["window"]]:
            if roles[begin]["sentence"] != roles[last]["sentence"]:
                break
            end = last + 1
            parts = [s["id"] for s in segments[begin:end]]
            candidates.append(f"({begin},{end},'window',{sql_ids(parts)})")
            if "alternative_id" in roles[begin]:
                parts[0] = roles[begin]["alternative_id"]
                candidates.append(f"({begin},{end},'alternative',{sql_ids(parts)})")
    if not candidates:
        return []
    sql_ids([resolution["prompt"]])
    sql = f"""
    WITH candidates(a,b,source,parts) AS (VALUES {','.join(candidates)}),
         windows AS MATERIALIZED (SELECT a,b,source,laplace_compose(parts) AS id FROM candidates)
    SELECT w.a,w.b,w.source,w.id FROM windows w
      JOIN entity e ON e.id=w.id WHERE w.id <> '{resolution["prompt"]}'::blake3;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    expected = sorted(result.stdout.splitlines())
    received = sorted(f"{s['begin']}|{s['end']}|{s['source']}|{s['id']}"
                      for s in resolution["spans"] if s["source"] in ("window", "alternative"))
    if received != expected:
        return [f"Window occurrences differ: expected {expected}, received {received}"]
    return []


def standalone_sql(policy):
    refused = ["laplace_text_id(convert_from(decode('" + name.encode("utf-8").hex()
               + "','hex'),'UTF8'))" for name in policy["refuse_predicate"]]
    predicates = sql_ids(policy["standalone_predicate_ids"])
    if not policy["standalone_predicate_ids"]:
        raise ValueError("Missing standalone predicates")
    return f"""
      UNION ALL
      SELECT h.ordinal, e.entity
      FROM (SELECT DISTINCT ordinal FROM claims WHERE hub) h
      CROSS JOIN input
      CROSS JOIN LATERAL laplace_claims_each(ARRAY[k[h.ordinal]],NULL::bigint,
          ARRAY[0]::smallint[],ARRAY[{','.join(refused)}]::blake3[],3::smallint,
          {predicates},3::bigint,NULL::blake3[],NULL::blake3[],
          NULL::smallint,NULL::smallint,NULL::smallint[]) e
      WHERE k[h.ordinal] = root
    """


def check_postings(conn, resolution, policy):
    """Replay only independently probed keys, keeping contextual occurrences distinct."""
    if resolution["scoped"]:
        raise ValueError("Unscoped posting reference requested for a restricted turn")
    if any(policy[k] for k in ("require_mask", "forbid_mask", "min_tier", "max_tier")):
        raise ValueError("Unfiltered reference cannot validate a form-restricted receipt")
    returned = resolution["postings"]
    postings = {row["id"]: row for row in returned}
    if len(postings) != len(returned):
        raise ValueError("Duplicate posting identity")
    sql_ids(postings)
    keys = []
    empty = dict(probed=False, contextual=True, claims=0, standing_claims=0, observations=0,
                 claim_saturated=False, observation_saturated=False)
    for key, row in postings.items():
        if row.get("probed", True):
            keys.append(key)
        elif row != dict(empty, id=key) or key == resolution["prompt"]:
            raise ValueError(f"Invalid contextual posting {row}")
    roles = resolution["roles"]
    required = {resolution["prompt"]}
    for role in roles:
        if role["weight"] > 0 or role["exact_probed"] or role.get("contextual"):
            required.add(role["id"])
        if "alternative_id" in role:
            required.add(role["alternative_id"])
    required.update(p["id"] for p in resolution["parents"] if p["exact_probed"])
    required.update(s["id"] for s in resolution["spans"])
    if missing := required.difference(postings):
        raise ValueError(f"Missing posting identities: {sorted(missing)}")
    for part in [*roles, *resolution["parents"]]:
        posting = postings.get(part["id"])
        if part["exact_probed"] != bool(posting and posting.get("probed", True)):
            raise ValueError(f"Occurrence probe mismatch {part}")
        if posting and "sentence" in part and (
                posting.get("contextual", False) != part.get("contextual", False)
                or posting["claim_saturated"] != part["claim_saturated"]):
            raise ValueError(f"Occurrence coverage mismatch {part}")
    for span in resolution["spans"]:
        posting = dict(probed=True, contextual=False)
        posting.update(postings[span["id"]])
        if any(span[k] != v for k, v in posting.items()):
            raise ValueError(f"Span coverage mismatch {span}")
    fan = int(resolution["fan"])
    elected = standalone_sql(policy) if len(roles) == 1 and policy["standalone_readings"] else ""
    sql = f"""
    WITH input AS (SELECT {sql_ids(keys)} AS k, '{resolution["prompt"]}'::blake3 AS root),
    claims AS MATERIALIZED (
      SELECT ordinal,entity,hub FROM input CROSS JOIN LATERAL
        laplace_holders(k,'{{}}'::blake3[],true,(-1)::smallint,{fan}::bigint,
                        1::smallint,NULL::smallint[],0::smallint)
    ), selected AS MATERIALIZED (
      SELECT ordinal,entity FROM claims WHERE NOT hub
      {elected}
    ), ids AS (SELECT array_agg(DISTINCT entity ORDER BY entity) AS a FROM selected),
    stood AS (SELECT a[s.ordinal] AS entity FROM ids CROSS JOIN LATERAL laplace_standings(a) s
              WHERE s.rating IS NOT NULL),
    testimony AS (
      SELECT ordinal,count(*) AS claims,count(stood.entity) AS standing_claims
      FROM selected LEFT JOIN stood USING(entity) GROUP BY ordinal
    ), observed AS (
      SELECT ordinal,count(*) FILTER (WHERE NOT hub) AS observations,bool_or(hub) AS saturated
      FROM input CROSS JOIN LATERAL laplace_holders(k,'{{}}'::blake3[],true,(-1)::smallint,
           {fan}::bigint,2::smallint,NULL::smallint[],0::smallint) GROUP BY ordinal
    )
    SELECT json_build_object('id', k[i]::text,'claims',coalesce(t.claims,0),
      'standing_claims',coalesce(t.standing_claims,0),'claim_saturated',
      EXISTS(SELECT FROM claims c WHERE c.ordinal=i AND c.hub),
      'observations',coalesce(o.observations,0),'observation_saturated',coalesce(o.saturated,false))
    FROM input CROSS JOIN LATERAL generate_subscripts(k,1) i
    LEFT JOIN testimony t ON t.ordinal=i LEFT JOIN observed o ON o.ordinal=i ORDER BY i;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    expected = [json.loads(line) for line in result.stdout.splitlines()]
    return [f"Posting mismatch {postings[key]} vs {reference}"
            for key, reference in zip(keys, expected, strict=True) if postings[key] != reference]


def check_parents(conn, resolution):
    """Recompose each nested parent and the root from the recorded child order."""
    roles = resolution["roles"]
    if len(roles) == 1:
        if roles[0]["id"] != resolution["prompt"] or roles[0]["tier"] != resolution["prompt_tier"]:
            raise ValueError("Unary prompt did not collapse to its child")
        return []
    nodes = {i: (i + 1, r["tier"], r["id"]) for i, r in enumerate(roles)}
    root = dict(begin=0, end=len(roles), id=resolution["prompt"], tier=resolution["prompt_tier"])
    checks = []
    for parent in [*resolution["parents"], root]:
        start = i = parent["begin"]
        end = parent["end"]
        children = []
        height = 0
        while i < end:
            i, tier, key = nodes.pop(i)
            if not re.fullmatch("[0-9a-f]{32}", key):
                raise ValueError("Invalid composition handle")
            children.append(key)
            height = max(height, tier)
        if i != end or len(children) < 2 or height + 1 != parent["tier"]:
            raise ValueError(f"Invalid composition interval {start}..{end}")
        key = parent["id"]
        if not re.fullmatch("[0-9a-f]{32}", key):
            raise ValueError("Invalid parent handle")
        nodes[start] = (end, height + 1, key)
        checks.append(f"('{key}'::blake3,'{{{','.join(children)}}}'::blake3[])")
    for span in resolution.get("spans", []):
        a, b, kind = span["begin"], span["end"], span["source"]
        if not 0 <= a < b - 1 < len(roles) or span["sentence"] != roles[a]["sentence"]:
            raise ValueError(f"Invalid span boundaries {span}")
        if kind == "parent":
            if not any((p["begin"], p["end"], p["id"]) == (a, b, span["id"])
                       for p in resolution["parents"]):
                raise ValueError(f"Unregistered nested parent {span}")
            continue
        if kind not in ("alternative", "window", "anchor", "packed"):
            raise ValueError(f"Unknown span source {kind}")
        if roles[a]["sentence"] != roles[b-1]["sentence"]:
            raise ValueError(f"Window crossed sentence boundary {span}")
        parts = [r["id"] for r in roles[a:b]]
        if kind == "alternative":
            parts[0] = roles[a]["alternative_id"]
        sql_ids([span["id"]])
        checks.append(f"('{span['id']}'::blake3,{sql_ids(parts)})")
    sql = ("SELECT id FROM (VALUES " + ",".join(checks) +
           ") v(id,parts) WHERE laplace_compose(parts) IS DISTINCT FROM id;")
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    return [f"Composition failed readback: {key}" for key in result.stdout.splitlines()]


def salience_turn(engine, conn, prompt):
    result = run([engine, "turn", "-d", conn, "--read", "--as", "transfer-check",
                  "--session", "stateless", "--seed", "1", "--receipt-stdout", "--", prompt])
    events = [json.loads(line) for line in result.stdout.splitlines()]
    witness, = (e for e in events if e["event"] == "witness")
    work, = (e for e in events if e["event"] == "work")
    if witness["witnessed"] or work["truncated"]:
        raise RuntimeError("Expected a read-only turn without truncation")
    errors = check_salience(engine, conn, prompt, events)
    resolution, = (e for e in events if e["event"] == "resolve")
    answer, = (e for e in events if e["event"] == "realize")
    print(json.dumps(dict(prompt=resolution["prompt"], positions=len(resolution["roles"]),
                          decision=answer["decision_id"], disposition=answer["disposition"],
                          probes=work["db_probes"], errors=errors)), flush=True)
    return len(errors)


def inspect(conn, entity):
    if not re.fullmatch("[0-9a-f]{32}", entity):
        raise ValueError(entity)
    sql = f"""
    SELECT json_build_object(
        'id',p.entity::text,'mask',p.mask,'tier',p.tier,
        'parts',laplace_parts(p.path)::text[],
        'labels',ARRAY(SELECT left(content,120)
                       FROM laplace_labels(laplace_parts(p.path)) ORDER BY i),
        'recomposes',laplace_compose(laplace_parts(p.path))=p.entity,
        'witnesses',(SELECT json_agg(json_build_object(
          'id',a.witness::text,'games',a.games,'score',a.score))
          FROM attestation a WHERE a.claim=p.entity AND a.witness<>a.claim),
        'rating',(SELECT rating FROM consensus WHERE claim=p.entity),
        'matches',(SELECT matches FROM consensus WHERE claim=p.entity))
    FROM physicality p WHERE p.entity='{entity}'::blake3;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    return [json.loads(line) for line in result.stdout.splitlines()]


def check_ordered_receipt(conn, receipt):
    """Replay a continuous read-only sequence against its stored source paths.

    Each step may have a different supplier. Every supplier must contain the
    entire credited prompt suffix followed by the actual successive outputs.
    This checks the trajectory, not a source's authority to make a claim.
    """
    events = list(map(json.loads, receipt.read_text(encoding="utf-8-sig").splitlines()))
    resolution, = (e for e in events if e["event"] == "resolve")
    work, = (e for e in events if e["event"] == "work")
    witness, = (e for e in events if e["event"] == "witness")
    steps = [e for e in events if e["event"] == "step"]
    if not steps or len(steps) != work["tokens_out"] or work["truncated"] or witness["witnessed"]:
        raise ValueError("Expected a complete, read-only ordered continuation")
    trajectory = [r["id"] for r in resolution["roles"]]
    sources = set()
    for i, step in enumerate(steps, 1):
        source = step.get("ordered_path", "")
        if (step["step"] != i or step["kind"] != "follows" or step.get("ordered_matches", 0) < 1
                or step["claim_id"] is not None or not re.fullmatch("[0-9a-f]{32}", source)):
            raise ValueError(f"Missing ordered supplier on step {i}")
        sources.add(source)
    ids = ",".join(f"'{v}'" for v in sorted(sources))
    sql = f"""
    SELECT json_build_object('id',entity::text,'parts',laplace_parts(path)::text[],
                             'exact',laplace_compose(laplace_parts(path))=entity)
    FROM laplace_paths(ARRAY[{ids}]::blake3[]);
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn],
                 "-c statement_timeout=20000 -c lock_timeout=3000", sql)
    paths = {p["id"]: p["parts"] for p in map(json.loads, result.stdout.splitlines()) if p["exact"]}
    if sources != paths.keys():
        raise ValueError("An ordered supplier was absent or failed recomposition")
    matched = 0
    for step in steps:
        length = step["continuity"]
        if not matched < length <= len(trajectory):
            raise ValueError(f"Lost ordered context on step {step['step']}")
        expected = trajectory[-length:] + [step["id"]]
        parts = paths[step["ordered_path"]]
        starts = [i for i in range(len(parts) - length) if parts[i:i + length + 1] == expected]
        if not starts:
            raise ValueError(f"Step {step['step']} does not follow its credited sequence")
        print(json.dumps(dict(step=step["step"], source=step["ordered_path"],
                              starts=starts, continuity=length)), flush=True)
        trajectory.append(step["id"])
        matched = length
    return 0


def check_ordered(engine, conn):
    """Derive successive outputs from an actual packed definition in the substrate."""
    source, = inspect(conn, "c7305a9ee2a13033c706e2f4d0822607")
    labels, ids = source["labels"], source["parts"]
    if not source["recomposes"] or len(labels) != 18 or len(ids) != len(labels):
        raise ValueError("Source observation did not recompose")
    for start, end, reverse in [(13, 17, False), (13, 17, True), (10, 15, False), (10, 16, False)]:
        # Retain every separator. In the control, swap only the two words.
        parts = labels[start:end]
        if reverse:
            parts[0], parts[2] = parts[2], parts[0]
        prompt = "".join(parts)
        expected = "" if reverse else "".join(labels[end:])
        result = run([engine, "turn", "-d", conn, "--read", "--as", "transfer-check",
                      "--session", "stateless", "--seed", "1", "--receipt-stdout", "--", prompt])
        events = list(map(json.loads, result.stdout.splitlines()))
        single = {e["event"]: e for e in events}
        steps = [e for e in events if e["event"] == "step"]
        answer = single["realize"]
        if (single["work"]["truncated"] or single["witness"]["witnessed"] or
                answer["text"] != expected or (reverse and steps) or
                not answer["disposition"].startswith("abstained:" if reverse else "complete:")):
            raise ValueError(f"Unexpected continuation for {prompt!r}: {answer}")
        if not reverse:
            for i, (step, key) in enumerate(zip(steps, ids[end:], strict=True)):
                if (step["kind"] != "follows" or step["id"] != key or step["text"] != labels[end+i] or
                        step["continuity"] != end-start+i or step["ordered_path"] != source["id"] or
                        step["ordered_matches"] < 1 or step["claim_id"] is not None):
                    raise ValueError(f"Continuation detached from its packed path: {step}")
        print(json.dumps(dict(prompt=prompt, text=expected, steps=len(steps),
                              decision=answer["decision_id"])), flush=True)
    return 0


def check_gloss(engine, conn):
    """Build the required source and operator edges from the input senses.
    The terminal claim must spell the returned text and have its own standing.
    """
    sql = """
    WITH operators AS (
        SELECT word, laplace_text_id(word) w, laplace_text_id(ili) concept
        FROM (VALUES ('mean','i26268'), ('signify','i26268')) v(word,ili)
    ), op_edges AS (
        SELECT word, concept,
               laplace_compose(ARRAY[w,laplace_text_id('eng'),concept]) sense,
               laplace_compose(ARRAY[w,laplace_text_id('lexical sense'),
                                     laplace_compose(ARRAY[w,laplace_text_id('eng'),concept])]) claim
        FROM operators
    ), lightning_candidates AS (
        SELECT 'lightning'::text AS word,
               (laplace_parts(sp.path))[3] AS concept,
               (laplace_parts(p.path))[3] AS sense,
               p.entity AS claim,
               c.rating,
               COALESCE((
                   SELECT CASE WHEN lbl.content ~ '^[0-9]+$' THEN lbl.content::int ELSE 0 END
                   FROM physicality up
                   JOIN consensus uc ON uc.claim = up.entity
                   CROSS JOIN LATERAL laplace_labels(ARRAY[(laplace_parts(up.path))[3]]) lbl
                   WHERE up.path @> ARRAY[(laplace_parts(p.path))[3], laplace_text_id('count of usages')]
                     AND cardinality(laplace_parts(up.path)) = 3
                     AND uc.matches > 0 AND uc.rating > 1500
                   ORDER BY uc.rating DESC LIMIT 1
               ), 0) AS usage_cnt
        FROM physicality p
        JOIN consensus c ON c.claim = p.entity
        JOIN physicality sp ON sp.entity = (laplace_parts(p.path))[3]
        WHERE p.path @> ARRAY[laplace_text_id('lightning'), laplace_text_id('lexical sense')]
          AND cardinality(laplace_parts(p.path)) = 3
          AND (laplace_parts(p.path))[1] = laplace_text_id('lightning')
          AND (laplace_parts(p.path))[2] = laplace_text_id('lexical sense')
          AND cardinality(laplace_parts(sp.path)) = 3
          AND (laplace_parts(sp.path))[2] = laplace_text_id('eng')
          AND c.matches > 0 AND c.rating > 1500
          AND laplace_compose(laplace_parts(p.path)) = p.entity
          AND EXISTS (SELECT 1 FROM attestation a WHERE a.claim = p.entity AND a.witness <> p.entity)
          AND EXISTS (
              SELECT 1 FROM physicality dp JOIN consensus dc ON dc.claim = dp.entity
              WHERE dp.path @> ARRAY[(laplace_parts(sp.path))[3], laplace_text_id('definition')]
                AND dc.matches > 0 AND dc.rating > 1500
          )
    ), lightning_top AS (
        SELECT word, concept, sense, claim
        FROM lightning_candidates
        ORDER BY usage_cnt DESC, rating DESC, claim ASC
        LIMIT 1
    ), all_edges AS (
        SELECT word, concept, sense, claim FROM lightning_top
        UNION ALL
        SELECT e.word, e.concept, e.sense, e.claim
        FROM op_edges e JOIN consensus c ON e.claim = c.claim JOIN physicality p ON p.entity = e.claim
        WHERE c.matches > 0 AND c.rating > 1500 AND laplace_compose(laplace_parts(p.path)) = e.claim
          AND EXISTS (SELECT 1 FROM attestation a WHERE a.claim = e.claim AND a.witness <> e.claim)
    )
    SELECT json_build_array(word, concept::text, sense::text, claim::text) FROM all_edges;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    edges = {word: parts for word, *parts in map(json.loads, result.stdout.splitlines())}
    if set(edges) != {"lightning", "mean", "signify"}:
        raise ValueError("Missing positive source or operator testimony")
    terminal = None
    mixed = "What is the frobnicated zelquat of lightning?"
    cases = [(mixed, None), ("What is lightning?", ""), ("What does lightning mean?", "mean"),
             ("What does lightning signify?", "signify"), ("What causes lightning?", None),
             ("What does frobnicated zelquat mean?", None), ("What does lightning mean mean?", None)]
    for prompt, operator in cases:
        result = run([engine, "turn", "-d", conn, "--read", "--as", "transfer-check",
                      "--session", "stateless", "--seed", "1", "--receipt-stdout", "--", prompt])
        events = list(map(json.loads, result.stdout.splitlines()))
        work, = (e for e in events if e["event"] == "work")
        witness, = (e for e in events if e["event"] == "witness")
        answer, = (e for e in events if e["event"] == "realize")
        steps = [e for e in events if e["event"] == "step"]
        if work["truncated"] or witness["witnessed"]:
            raise ValueError(f"Truncated or mutating turn for {prompt}")
        if operator is None:
            if steps or answer["text"] or not answer["disposition"].startswith("abstained"):
                raise ValueError(f"Unsupported emission for {prompt}")
            if prompt == mixed:
                errors = check_salience(engine, conn, prompt, events)
                if errors:
                    raise ValueError("\n".join(errors))
                resolution, = (e for e in events if e["event"] == "resolve")
                frontier, = (e for e in events if e["event"] == "frontier")
                missing, = (e for e in events if e["event"] == "unresolved_occurrences")
                raw = prompt.encode("utf-8")
                positions = {raw[r["offset"]:r["offset"] + r["length"]]: r["index"]
                             for r in resolution["roles"]}
                unknown = [positions[w] for w in (b"frobnicated", b"zelquat")]
                if any(not resolution["roles"][i]["exact_probed"] or
                       resolution["roles"][i]["exact_df"] != 0 or
                       resolution["roles"][i]["claim_saturated"] for i in unknown):
                    raise ValueError("Missing or incomplete exact posting probe for an unknown")
                field = {r["index"]: r for r in frontier["occurrences"]}
                if missing["indices"] != unknown or any(
                        not field[i]["open"] or field[i]["readings"] or "reading" in field[i] for i in unknown):
                    raise ValueError("Unresolved positions lost or assigned readings")
                known = field[positions[b"lightning"]]
                if not known["readings"] or not known.get("reading"):
                    raise ValueError("Missing terms suppressed a supported reading elsewhere in the prompt")
        else:
            step, = steps
            if [step["lexical_concept"], step["lexical_source_sense"], step["lexical_source_claim"]] != edges["lightning"]:
                raise ValueError(f"Wrong lexical sense for {prompt}")
            if operator and [step["reading_concept"], step["reading_claim"]] != edges[operator][::2]:
                raise ValueError(f"Unproven reading for {prompt}")
            if terminal is None:
                terminal = step["claim_id"]
                proof, = inspect(conn, terminal)
                if not (proof["recomposes"] and proof["matches"] and proof["rating"] > 1500 and proof["witnesses"]
                        and proof["parts"][0] == edges["lightning"][0] and proof["labels"][1] == "definition"):
                    raise ValueError("Missing definition testimony")
                rendered = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn],
                               sql=f"SELECT content FROM laplace_labels(ARRAY['{proof['parts'][2]}'::blake3]);")
                definition = rendered.stdout.rstrip("\r\n")
            if (step["claim_id"] != terminal or step["id"] != proof["parts"][2] or not definition
                    or step["text"] != definition or answer["text"] != definition):
                raise ValueError(f"Definition identity or rendering mismatch for {prompt}")
        print(json.dumps(dict(prompt=prompt, steps=len(steps), probes=work["db_probes"])), flush=True)
    return 0


def check_dialogue(tester, library, conn, witness, claims, first, bindings):
    """Send the same observation after different genuine answers, with a false-answer control."""
    import itertools
    keys = list(dict.fromkeys(k for k, _ in bindings))
    a, b = keys[:2]
    relations = [r for k, r in bindings if k == a]
    names = {k: claims[k, first][1] for k in keys}
    values = {v for _, v in claims.values()}
    sql = "SELECT json_build_array(s,laplace_text_id(s)::text) FROM unnest(ARRAY[" + ",".join(
        "convert_from(decode('" + v.encode().hex() + "','hex'),'UTF8')" for v in sorted(values)) + "]) s;"
    raw = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    handles = dict(json.loads(line) for line in raw.stdout.splitlines())
    programs = set()
    failures = 0

    def check(messages, expected):
        nonlocal failures
        result = run([tester, "--abi-dialogue", library, witness, "--", *itertools.chain(*messages)])
        record, = (json.loads(line[11:]) for line in result.stdout.splitlines() if line.startswith("ABI_RESULT "))
        before = sum(role == "user" for role, _ in messages[:-1])
        ok = (not record["truncated"] and record["ordinal"] == before + 1 and
              record["turns_before"] == before and record["program"] not in programs)
        programs.add(record["program"])
        if expected is None:
            ok = ok and not record["steps"] and not record["shares"] and record["response"] == "0"*32
        else:
            ok = (ok and record["response"] == handles[expected] and record["steps"] == [handles[expected]]
                  and record["shares"] == {witness: 10000})
        print("PASS" if ok else "FAIL", messages, "expected", expected, record["response"], flush=True)
        failures += not ok
        return ok

    history = []
    for rel in relations:
        question = ("user", f"{rel} {names[a]}")
        answer = claims[a, rel][1]
        if not check([question], answer):
            continue
        pair = [question, ("assistant", answer)]
        check(pair + [("user", names[b])], claims[b, rel][1])
        history += pair
        if len(history) > 2:
            check(history + [("user", names[b])], claims[b, rel][1])
        if claims[b, rel][1] != answer:
            check([question, ("assistant", claims[b, rel][1]), ("user", names[b])], None)
    return failures


def check_bindings(engine, conn, witness, subtags, dialogue=None):
    """Derive expected values from directed, in-scope claims before running the CLI."""
    if not re.fullmatch("[0-9a-f]{32}", witness):
        raise ValueError("Expected a witness ID")
    if subtags:
        bindings = [("iw", "preferred"), ("ji", "preferred")]
        first = "description"
    else:
        bindings = [("FR", "capital"), ("DE", "capital"), ("IT", "capital"), ("FR", "population")]
        first = "name"
    if dialogue and not subtags:
        bindings.append(("DE", "population"))
    subjects = ",".join(f"'{key}'" for key in sorted({k for k, _ in bindings}))
    relations = ",".join(f"laplace_text_id('{rel}')" for rel in sorted({first, *(r for _, r in bindings)}))
    sql = f"""
    SELECT json_build_array(k, q.entity::text,
        ARRAY(SELECT content FROM laplace_labels(laplace_parts(q.path)) ORDER BY i))
    FROM unnest(ARRAY[{subjects}]) k
    CROSS JOIN LATERAL laplace_claims_each(ARRAY[laplace_text_id(k)], NULL,
        ARRAY[0::smallint], '{{}}', 1::smallint,
        ARRAY[{relations}],
        3, NULL, ARRAY['{witness}'::blake3]) q
    WHERE q.matches>0 AND q.rating>1500 AND laplace_compose(laplace_parts(q.path))=q.entity;
    """
    result = run(["psql", "-XwqAt", "-v", "ON_ERROR_STOP=1", "-d", conn], sql=sql)
    claims = {}
    for line in result.stdout.splitlines():
        key, claim, (subject, relation, value) = json.loads(line)
        if subject != key or (key, relation) in claims:
            raise ValueError(f"Ambiguous or reversed source for {key} {relation}")
        claims[key, relation] = claim, value
    if not subtags and claims["FR", "capital"][1] != "Paris":
        raise ValueError("Selected testimony does not support the inventor's example")
    if dialogue:
        return check_dialogue(*dialogue, conn, witness, claims, first, bindings)
    cases = []
    for key, rel in bindings:
        name_id, label = claims[key, first]
        value_id, value = claims[key, rel]
        forms = [label, label.lower()]
        for form in forms:
            prompts = [f"{rel} {form}"]
            if (key, rel) == ("FR", "capital"):
                prompts += [f"the {rel} of {form} is", f"What is the {rel} of {form}?"]
            for prompt in prompts:
                cases.append((prompt, (value, value_id, name_id)))
    unsupported = ["capital France", "preferred Zorgblax"] if subtags else [
        "capital Zorgblax", "capital France France", "capital France Germany",
        "capital France Zorgblax", "capital EUR",
    ]
    cases.extend((q, None) for q in unsupported)
    failures = 0
    identities = {}
    for prompt, expected in cases:
        result = run([engine, "turn", "-d", conn, "--read", "--witness-ids", witness,
                      "--seed", "1", "--receipt-stdout", "--", prompt])
        events = [json.loads(s) for s in result.stdout.splitlines()]
        resolution, = (e for e in events if e["event"] == "resolve")
        answer, = (e for e in events if e["event"] == "realize")
        work, = (e for e in events if e["event"] == "work")
        admission, = (e for e in events if e["event"] == "witness")
        steps = [e for e in events if e["event"] == "step"]
        raw = prompt.encode("utf-8")
        for role in resolution["roles"]:
            pos = role["offset"]
            segment = raw[pos:pos+role["length"]]
            if identities.setdefault(segment, role["id"]) != role["id"]:
                raise ValueError(f"Input identity changed for {segment!r}")
        ok = resolution["scoped"] and not admission["witnessed"] and not work["truncated"]
        if expected:
            ok = (ok and len(steps) == 1 and answer["disposition"].startswith("complete:")
                  and (answer["text"], steps[0].get("claim_id"), steps[0].get("binding_claim")) == expected)
        else:
            ok = ok and not answer["text"] and answer["disposition"].startswith("abstained:")
        print("PASS" if ok else "FAIL", repr(prompt), repr(answer["text"]),
              answer["disposition"], work["wall_us"], flush=True)
        failures += not ok
    for key, _ in bindings:
        label = claims[key, first][1]
        if identities[label.encode()] == identities[label.lower().encode()]:
            raise ValueError(f"Case-distinct input handles collapsed for {label}")
    return failures


def audit(engine, conn, folder, prompt):
    folder.mkdir(parents=True, exist_ok=False)
    receipt = folder / "receipt.jsonl"
    start = time.perf_counter()
    result = run([engine, "turn", "-d", conn, "--read", "--session", folder.name,
                  "--receipt", str(receipt), "--", prompt],
                 "-c auto_explain.log_min_duration=0 -c auto_explain.log_level=warning "
                 "-c auto_explain.log_buffers=on -c auto_explain.log_analyze=on "
                 "-c auto_explain.log_timing=off -c auto_explain.log_parameter_max_length=0")
    elapsed = time.perf_counter() - start
    (folder / "plan.txt").write_text(result.stderr, encoding="utf-8")
    (folder / "trace.txt").write_text(result.stdout, encoding="utf-8")
    scans = re.findall(r"Function Scan on (laplace_\w+)", result.stderr)
    events = [json.loads(s) for s in receipt.read_text(encoding="utf-8").splitlines()]
    if not scans or not any(e.get("witnessed") is False for e in events):
        raise RuntimeError("Missing PostgreSQL execution plans or read-only receipt")
    rows = {}
    errors = check_salience(engine, conn, prompt, events)
    for step in (e for e in events if e["event"] == "step"):
        if "claim_id" not in step:
            raise RuntimeError("Engine does not report claim provenance")
        if step.get("trajectory_votes", 0) >= 2:
            if not step.get("trajectory_first") or not step.get("trajectory_second") or (
                    step["trajectory_first"] == step["trajectory_second"]):
                errors.append("missing or duplicate trajectory evidence")
        for key in ("claim_id", "binding_claim", "navigation_claim", "trajectory_first", "trajectory_second"):
            entity = step.get(key)
            if not entity:
                continue
            if entity not in rows:
                rows[entity] = inspect(conn, entity)
            paths = rows[entity]
            if not paths or not all(p["recomposes"] for p in paths):
                errors.append(f"{key} {entity} missing or failed ordered composition")
            if key in ("claim_id", "binding_claim") and not any(p["witnesses"] and p["matches"] for p in paths):
                errors.append(f"no testimony or standing for {entity}")
            if key == "binding_claim":
                properties = rows.get(step.get("claim_id"), [])
                if not any(len(n["parts"]) == len(p["parts"]) == 3 and
                           n["parts"][0] == p["parts"][0] and n["parts"][1] != p["parts"][1]
                           and p["parts"][2] == step["id"]
                           for n in paths for p in properties):
                    errors.append(f"{entity} does not bind the subject of the selected property")
            elif key != "navigation_claim" and not any(step["id"] in p["parts"] for p in paths):
                errors.append(f"{key} {entity} does not contain selected ID")
    answer = next(e for e in events if e["event"] == "realize")
    report = dict(prompt=prompt, answer=answer["text"], disposition=answer["disposition"],
                  elapsed_seconds=elapsed, scans=scans, evidence=rows, errors=errors)
    (folder / "evidence.json").write_text(json.dumps(report, indent=2, ensure_ascii=False),
                                          encoding="utf-8")
    print(prompt, repr(answer["text"]), round(elapsed, 3), len(scans), errors, flush=True)
    return len(errors)


if __name__ == "__main__":
    import argparse, shutil, tempfile

    def discover_engine():
        return shutil.which("laplace") or "laplace"

    def discover_conn(exe, config_file=None, db_override=None):
        cmd = [exe]
        if config_file:
            cmd += ["--config", config_file]
        if db_override:
            cmd += ["-d", db_override]
        cmd += ["--where"]
        info = json.loads(subprocess.check_output(cmd, text=True, timeout=15))
        host = info.get("database_host") or "127.0.0.1"
        db = db_override or info.get("database") or "laplace"
        role = info.get("database_role") or "laplace"
        return f"host={host} dbname={db} user={role}", info.get("work") or tempfile.gettempdir()

    # Keep legacy positional modes (4+ args with executable + conninfo) 100% compatible.
    if len(sys.argv) >= 5 and not sys.argv[1].startswith("-") and ("=" in sys.argv[2] or "://" in sys.argv[2]):
        executable, database, root, *prompts = sys.argv[1:]
        failures = sum(audit(executable, database, Path(root) / f"forward-{i}", prompt)
                       for i, prompt in enumerate(prompts))
        sys.exit(bool(failures))
    if len(sys.argv) >= 5 and sys.argv[1] == "--salience" and not sys.argv[2].startswith("-") and ("=" in sys.argv[3] or "://" in sys.argv[3]):
        executable, database, *prompts = sys.argv[2:]
        sys.exit(bool(sum(salience_turn(executable, database, p) for p in prompts)))

    parser = argparse.ArgumentParser(description="Exercise the real CLI and independently inspect its evidence in a populated DB.")
    parser.add_argument("--engine", default=None, help="Path to laplace executable (default: discover from PATH)")
    parser.add_argument("--config", "-C", default=None, help="Explicit configuration file")
    parser.add_argument("-d", "--database", default=None, help="Database name or libpq conninfo (default: active config)")
    parser.add_argument("--out", default=None, help="Output directory for evidence reports")
    parser.add_argument("--dialogue", nargs=2, metavar=("ABI_TESTER", "LIBRARY"), help="Verify replies with a selected witness through the read-only ABI")
    parser.add_argument("--salience", action="store_true", help="Run salience-only verification")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--gloss", action="store_true", help="Check glossary readings and unsupported prompts")
    modes.add_argument("--ordered-receipt", type=Path, help="Replay a saved continuous ordered receipt")
    modes.add_argument("--ordered", action="store_true", help="Check ordered continuations and a reversed control")
    modes.add_argument("--geonames", metavar="WITNESS", help="Check country properties and unsupported combinations")
    modes.add_argument("--subtags", metavar="WITNESS", help="Check language subtag properties and scope isolation")
    parser.add_argument("prompts", nargs="*", help="One or more prompts to verify")
    args = parser.parse_args()
    selected = args.geonames or args.subtags
    if args.dialogue and not selected:
        parser.error("Select a live witness for the dialogue test")
    if selected and (args.salience or args.prompts):
        parser.error("Witness checks supply their own prompts")
    if (args.gloss or args.ordered or args.ordered_receipt) and (args.salience or args.prompts):
        parser.error("Gloss and ordered checks supply their own prompts")
    if not selected and not args.gloss and not args.ordered and not args.ordered_receipt and not args.prompts:
        parser.error("Supply prompts, --geonames WITNESS or --subtags WITNESS")

    executable = args.engine or discover_engine()
    if args.database and ("=" in args.database or "://" in args.database):
        database, work = args.database, tempfile.gettempdir()
    else:
        database, work = discover_conn(executable, args.config, args.database)
    if selected:
        sys.exit(bool(check_bindings(executable, database, selected, bool(args.subtags), args.dialogue)))
    if args.gloss:
        sys.exit(check_gloss(executable, database))
    if args.ordered_receipt:
        sys.exit(check_ordered_receipt(database, args.ordered_receipt))
    if args.ordered:
        sys.exit(check_ordered(executable, database))
    if args.salience:
        sys.exit(bool(sum(salience_turn(executable, database, p) for p in args.prompts)))
    out_root = Path(args.out) if args.out else Path(work) / f"logs/live-forward-{int(time.time())}"
    failures = sum(audit(executable, database, out_root / f"forward-{i}", prompt)
                   for i, prompt in enumerate(args.prompts))
    sys.exit(bool(failures))
