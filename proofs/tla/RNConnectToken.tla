--------------------------- MODULE RNConnectToken ---------------------------
(***************************************************************************)
(* The version 3 connect token's admission rule (standard/TRANSPORT.md t6, *)
(* t6.4 and t6.6): the backend seals each token's private block with      *)
(* XChaCha20-Poly1305 under the server key of the one server it names,     *)
(* with the public fields as associated data, and a server admits a token *)
(* only when its version is 3, its server key id is its own key's id, and *)
(* the seal opens under its own key with the token's public fields as     *)
(* associated data.                                                        *)
(*                                                                         *)
(* A token is a record.  Its public bytes are ver, f (every other public  *)
(* field: protocol id, times, timeout, addresses, folded into one value), *)
(* kid (the server key id) and n (the token nonce, which also names the   *)
(* token).  Its seal is sk, the key it was sealed under, and sad, the     *)
(* associated data it was sealed with.  The AEAD is abstract and ideal:   *)
(* a seal opens under key k with associated data a exactly when sk = k     *)
(* and sad = a, and no one makes a seal under a key they do not hold.     *)
(* The attacker holds every seal ever minted (it reads the wire), the    *)
(* seals of the version 2 tokens of the previous deployment, and the keys *)
(* of the servers in Compromised.  It presents any seal it holds with any *)
(* public bytes it likes (a presentation is a seal and a choice of ver,   *)
(* f and kid), which is every rewrite of a captured token at once; it    *)
(* cannot change a seal.                                                   *)
(*                                                                         *)
(* Keys are named by the server they belong to; KeyOf(s) is s, and two     *)
(* servers never share a key (t6.6 rule 5).  KeyId is injective.           *)
(*                                                                         *)
(* Invariants: OnlyCurrentVersion (no version 2 token is admitted),        *)
(* ForThisServer (a server admits only a token the backend minted for it, *)
(* unless that server's own key is compromised) and PublicFieldsIntact    *)
(* (an admitted token's public bytes are exactly as minted).  The plants  *)
(* are the reversed witnesses, each a code fault the check must catch:    *)
(*   Plant = "acceptv2"  a server that still admits version 2 tokens by  *)
(*                       the version 2 rule: OnlyCurrentVersion fails;    *)
(*   Plant = "sharedkey" server keys derived without the server id, so   *)
(*                       every server holds one key: ForThisServer fails; *)
(*   Plant = "noad"      the open without the public fields as           *)
(*                       associated data: PublicFieldsIntact fails.        *)
(* The code that implements Admit is rocketnet_open_connect_token in      *)
(* sdk/rocketnet_connect_token.cpp; Mint is                               *)
(* rocketnet_write_connect_token.                                          *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Servers,      \* the servers of the deployment
    Compromised,  \* servers whose key the attacker holds
    Fields,       \* the values the folded public fields can take
    MaxMints,     \* the most tokens minted in one behaviour
    Plant         \* "none", or one reversed witness above

ASSUME /\ Compromised \subseteq Servers
       /\ MaxMints \in Nat \ {0}
       /\ Plant \in {"none", "acceptv2", "sharedkey", "noad"}

\* the version 2 seal: a signature and a sealed box, both abstract
V2Seal == "v2"

\* t6.6: one key per server.  The "sharedkey" plant derives every server's
\* key from the master key alone, so all servers hold the first one.
KeyOf(s) == IF Plant = "sharedkey" THEN CHOOSE x \in Servers : TRUE ELSE s
\* t6.6 rule 3: the key id is a hash of the key, injective here
KeyId(k) == k
KeyIds == {KeyId(KeyOf(s)) : s \in Servers}

\* the associated data a seal covers: t6.2 bytes 0 to 71 (version, the
\* public fields, the pad, the key id); the nonce is the seal's own input
AD(ver, f, kid) == <<ver, f, kid>>

Seal == [n : 0..MaxMints, sk : Servers \cup {V2Seal}, sad : {2, 3} \X Fields \X KeyIds]

SealOf(t) == [n |-> t.n, sk |-> t.sk, sad |-> t.sad]

\* a presentation: a held seal under public bytes of the attacker's choice
Present(w, v, f, k) == [ver |-> v, f |-> f, kid |-> k, n |-> w.n, sk |-> w.sk, sad |-> w.sad]

Token == [ver : {2, 3}, f : Fields, kid : KeyIds, n : 0..MaxMints,
          sk : Servers \cup {V2Seal}, sad : {2, 3} \X Fields \X KeyIds]

\* the version 2 tokens the previous deployment minted, one per server and
\* field value; nonce 0 names none of them uniquely, and none is minted
V2Tokens == {[ver |-> 2, f |-> f, kid |-> KeyId(KeyOf(s)), n |-> 0,
              sk |-> V2Seal, sad |-> AD(2, f, KeyId(KeyOf(s)))] :
             s \in Servers, f \in Fields}

VARIABLES
    minted,    \* set of [srv, tok]: the tokens the backend minted, and for whom
    wire,      \* set of seals [sk, sad, n] the attacker holds
    accepted,  \* set of <<server, token>> admitted
    next       \* the next token nonce

vars == <<minted, wire, accepted, next>>

TypeOK ==
    /\ minted \subseteq [srv : Servers, tok : Token]
    /\ wire \subseteq Seal
    /\ accepted \subseteq Servers \X Token
    /\ next \in 1..MaxMints + 1

Init ==
    /\ minted = {}
    /\ wire = {SealOf(t) : t \in V2Tokens}
    /\ accepted = {}
    /\ next = 1

SealFor(s, f, n) ==
    [ver |-> 3, f |-> f, kid |-> KeyId(KeyOf(s)), n |-> n,
     sk |-> KeyOf(s), sad |-> AD(3, f, KeyId(KeyOf(s)))]

\* the backend mints a token for server s (rocketnet_write_connect_token)
Mint(s, f) ==
    /\ next <= MaxMints
    /\ minted' = minted \cup {[srv |-> s, tok |-> SealFor(s, f, next)]}
    /\ wire' = wire \cup {SealOf(SealFor(s, f, next))}
    /\ next' = next + 1
    /\ UNCHANGED accepted

\* the attacker mints for a server whose key it holds
AttackerMint(c, f) ==
    /\ c \in Compromised
    /\ next <= MaxMints
    /\ wire' = wire \cup {SealOf(SealFor(c, f, next))}
    /\ next' = next + 1
    /\ UNCHANGED <<minted, accepted>>

\* t6.4 check 4: the open.  The "noad" plant opens without the associated
\* data, so only the key has to match.
Opens(s, t) ==
    /\ t.sk = KeyOf(s)
    /\ (Plant = "noad" \/ t.sad = AD(t.ver, t.f, t.kid))

\* the version 2 rule the "acceptv2" plant keeps: a signed, sealed token
\* whose bytes are as signed
V2Valid(s, t) ==
    /\ t.sk = V2Seal
    /\ t.kid = KeyId(KeyOf(s))
    /\ t.sad = AD(2, t.f, t.kid)

\* t6.4 in order: version, (flags, pad: not modelled), key id, open
Admits(s, t) ==
    \/ /\ t.ver = 3
       /\ t.kid = KeyId(KeyOf(s))
       /\ Opens(s, t)
    \/ /\ Plant = "acceptv2"
       /\ t.ver = 2
       /\ V2Valid(s, t)

\* a server admits a presented token (rocketnet_open_connect_token)
Admit(s, t) ==
    /\ Admits(s, t)
    /\ <<s, t>> \notin accepted
    /\ accepted' = accepted \cup {<<s, t>>}
    /\ UNCHANGED <<minted, wire, next>>

\* a server refuses a presented token: nothing changes
Refuse(s, t) ==
    /\ ~Admits(s, t)
    /\ UNCHANGED vars

Next ==
    \/ \E s \in Servers, f \in Fields : Mint(s, f)
    \/ \E c \in Servers, f \in Fields : AttackerMint(c, f)
    \/ \E s \in Servers, w \in wire, v \in {2, 3}, f \in Fields, k \in KeyIds :
           Admit(s, Present(w, v, f, k))
    \/ \E s \in Servers, w \in wire, v \in {2, 3}, f \in Fields, k \in KeyIds :
           Refuse(s, Present(w, v, f, k))

Spec == Init /\ [][Next]_vars

\* no token of an earlier version is admitted (t6 rule 2)
OnlyCurrentVersion == \A p \in accepted : p[2].ver = 3

\* a server admits only what the backend minted for it, unless its own key
\* is in the attacker's hands (t6.6: a leaked key admits to that server only)
ForThisServer ==
    \A p \in accepted :
        p[1] \in Compromised \/ \E m \in minted : m.srv = p[1] /\ m.tok.n = p[2].n

\* an admitted token's public bytes are exactly as the backend minted them
PublicFieldsIntact ==
    \A p \in accepted :
        p[1] \in Compromised \/ \E m \in minted : m.tok = p[2]

\* the reach witness: some honest token is admitted (a config that names
\* this as an invariant must fail, showing Admit is not vacuous)
NothingAdmitted == accepted = {}

=============================================================================
