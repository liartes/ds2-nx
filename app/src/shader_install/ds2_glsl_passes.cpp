// opdarkness - passes du GLSL final pour uam (ds2_glsl_passes.h), traduction fidèle de tools/renut/deko3d_glsl_opt.py.
// Chaque expression régulière du script est réécrite à la main ; les commentaires en rappellent la forme.

#include "ds2_glsl_passes.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ds2::passes_glsl {
namespace {

constexpr size_t npos = std::string::npos;

// \s de Python pour un texte ASCII (str.strip enlève les mêmes).
bool Blanc(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
bool Chiffre(char c) { return c >= '0' && c <= '9'; }
// \w
bool Mot(char c) { return Chiffre(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

std::string Strip(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && Blanc(s[a])) ++a;
  while (b > a && Blanc(s[b - 1])) --b;
  return s.substr(a, b - a);
}
std::string RStrip(const std::string& s) {
  size_t b = s.size();
  while (b > 0 && Blanc(s[b - 1])) --b;
  return s.substr(0, b);
}
// Les blancs de tête (s[:len(s) - len(s.lstrip())]).
std::string Tete(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && Blanc(s[a])) ++a;
  return s.substr(0, a);
}
bool Commence(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

std::vector<std::string> Lignes(const std::string& s) {
  std::vector<std::string> l;
  size_t a = 0;
  for (;;) {
    const size_t b = s.find('\n', a);
    if (b == npos) {
      l.push_back(s.substr(a));
      return l;
    }
    l.push_back(s.substr(a, b - a));
    a = b + 1;
  }
}
std::string Joindre(const std::vector<std::string>& l) {
  std::string s;
  for (size_t i = 0; i < l.size(); ++i) {
    if (i) s += '\n';
    s += l[i];
  }
  return s;
}

// matching() : l'indice de la fermante qui répond à l'ouvrante de `debut`, ou npos.
size_t Fermante(const std::string& t, size_t debut, char ouvre, char ferme) {
  int profondeur = 0;
  for (size_t i = debut; i < t.size(); ++i) {
    if (t[i] == ouvre) {
      ++profondeur;
    } else if (t[i] == ferme) {
      if (--profondeur == 0) return i;
    }
  }
  return npos;
}

// main_span() : [a, b) du corps de main().
bool CorpsMain(const std::string& t, size_t& a, size_t& b) {
  static constexpr char kMain[] = "\nvoid main()\n{";
  const size_t m = t.find(kMain);
  if (m == npos) return false;
  const size_t ouvre = m + sizeof(kMain) - 2;
  const size_t ferme = Fermante(t, ouvre, '{', '}');
  if (ferme == npos) return false;
  a = ouvre + 1;
  b = ferme;
  return true;
}

std::string AvantMain(const std::string& t, const std::string& code) {
  const size_t at = t.find("\nvoid main()");
  if (at == npos) return t;
  return t.substr(0, at + 1) + code + t.substr(at + 1);
}

template <class F>
std::string SurMain(const std::string& t, F&& f) {
  size_t a, b;
  if (!CorpsMain(t, a, b)) return t;
  return t.substr(0, a) + f(t.substr(a, b - a)) + t.substr(b);
}

// `_\d+` à `i` : la fin des chiffres, ou npos (pas de `_` suivi d'au moins un chiffre).
size_t FinVariable(const std::string& s, size_t i) {
  if (i + 1 >= s.size() || s[i] != '_' || !Chiffre(s[i + 1])) return npos;
  size_t j = i + 1;
  while (j < s.size() && Chiffre(s[j])) ++j;
  return j;
}
// (?<![\w.]) à i
bool PasApresMotOuPoint(const std::string& s, size_t i) { return i == 0 || !(Mot(s[i - 1]) || s[i - 1] == '.'); }

// ------------------------------------------------------------------------------------------------------------------
// vsout

// ^layout\(location = (\d+)\) out (\w+) (\w+);$ sur une ligne : (emplacement, nom).
bool LigneSortie(const std::string& l, int& emplacement, std::string& nom) {
  static constexpr char kTete[] = "layout(location = ";
  if (!Commence(l, kTete)) return false;
  size_t i = sizeof(kTete) - 1, j = i;
  while (j < l.size() && Chiffre(l[j])) ++j;
  if (j == i || l.compare(j, 6, ") out ") != 0) return false;
  long v = 0;
  for (size_t k = i; k < j; ++k) v = v * 10 + (l[k] - '0'), v = v > 100000 ? 100000 : v;
  size_t t = j + 6, u = t;
  while (u < l.size() && Mot(l[u])) ++u;
  if (u == t || u >= l.size() || l[u] != ' ') return false;
  size_t n = u + 1, w = n;
  while (w < l.size() && Mot(l[w])) ++w;
  if (w == n || w + 1 != l.size() || l[w] != ';') return false;
  emplacement = int(v);
  nom = l.substr(n, w - n);
  return true;
}

// (?<![\w.])nom\b
size_t Usages(const std::string& corps, const std::string& nom) {
  size_t n = 0;
  for (size_t p = corps.find(nom); p != npos; p = corps.find(nom, p + 1)) {
    const size_t f = p + nom.size();
    if (PasApresMotOuPoint(corps, p) && (f >= corps.size() || !Mot(corps[f]))) ++n;
  }
  return n;
}

// ^(\s*)(nom(?:\.[xyzw]+)?\s*=[^=][^;]*;)$ essayé au début de ligne p : fin des blancs de tête et fin de l'écriture.
bool Ecriture(const std::string& c, size_t p, const std::string& nom, size_t& blancs, size_t& fin) {
  size_t i = p;
  while (i < c.size() && Blanc(c[i])) ++i;
  if (c.compare(i, nom.size(), nom) != 0) return false;
  blancs = i;
  i += nom.size();
  if (i < c.size() && c[i] == '.') {
    size_t j = i + 1;
    while (j < c.size() && (c[j] == 'x' || c[j] == 'y' || c[j] == 'z' || c[j] == 'w')) ++j;
    if (j > i + 1) i = j;
  }
  while (i < c.size() && Blanc(c[i])) ++i;
  if (i + 1 >= c.size() || c[i] != '=' || c[i + 1] == '=') return false;
  const size_t pv = c.find(';', i + 2);
  if (pv == npos || !(pv + 1 == c.size() || c[pv + 1] == '\n')) return false;
  fin = pv + 1;
  return true;
}

// Les écritures de `nom` dans l'ordre (finditer : on reprend après chaque écriture trouvée).
std::vector<std::pair<size_t, std::pair<size_t, size_t>>> Ecritures(const std::string& c, const std::string& nom) {
  std::vector<std::pair<size_t, std::pair<size_t, size_t>>> r;
  size_t reprise = 0;
  for (size_t p = 0; p <= c.size();) {
    if (p >= reprise && (p == 0 || c[p - 1] == '\n')) {
      size_t blancs, fin;
      if (Ecriture(c, p, nom, blancs, fin)) {
        r.push_back({p, {blancs, fin}});
        reprise = fin;
        p = fin;
        continue;
      }
    }
    const size_t nl = c.find('\n', p);
    if (nl == npos) break;
    p = nl + 1;
  }
  return r;
}

}  // namespace

std::string VsOut(const std::string& texte) {
  std::vector<std::pair<int, std::string>> sorties;
  for (const std::string& l : Lignes(texte)) {
    int e;
    std::string nom;
    if (LigneSortie(l, e, nom) && e < 32) sorties.push_back({e, nom});
  }
  if (sorties.empty()) return texte;
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  std::string corps = texte.substr(a, b - a);
  int faites = 0;
  for (const auto& [e, nom] : sorties) {
    const auto ecr = Ecritures(corps, nom);
    if (ecr.empty() || ecr.size() != Usages(corps, nom)) continue;
    std::string neuf;
    size_t avant = 0;
    for (const auto& [p, bf] : ecr) {
      neuf += corps.substr(avant, p - avant);
      neuf += corps.substr(p, bf.first - p);
      neuf += "if ((g_banjoVsOutputs & " + std::to_string(1ull << e) + "u) != 0u) { ";
      neuf += corps.substr(bf.first, bf.second - bf.first);
      neuf += " }";
      avant = bf.second;
    }
    neuf += corps.substr(avant);
    corps = std::move(neuf);
    ++faites;
  }
  if (!faites) return texte;
  return AvantMain(texte.substr(0, a) + corps + texte.substr(b),
                   "#ifndef SPIRV_CROSS_CONSTANT_ID_905\n#define SPIRV_CROSS_CONSTANT_ID_905 4294967295u\n#endif\n"
                   "const uint g_banjoVsOutputs = SPIRV_CROSS_CONSTANT_ID_905;\n");
}

// ------------------------------------------------------------------------------------------------------------------
// pred

namespace {

struct Bloc {
  size_t retrait;
  std::string var;  // vide : bloc sans condition connue
  bool val;
};

// ^(\s*)(?:else )?if \((!?)(_\d+)\)$
bool LigneSi(const std::string& l, std::string& blancs, bool& non, std::string& var) {
  size_t i = 0;
  while (i < l.size() && Blanc(l[i])) ++i;
  blancs = l.substr(0, i);
  if (l.compare(i, 5, "else ") == 0 && l.compare(i + 5, 4, "if (") == 0) i += 5;
  if (l.compare(i, 4, "if (") != 0) return false;
  i += 4;
  non = i < l.size() && l[i] == '!';
  if (non) ++i;
  const size_t f = FinVariable(l, i);
  if (f == npos || f + 1 != l.size() || l[f] != ')') return false;
  var = l.substr(i, f - i);
  return true;
}

}  // namespace

std::string Pred(const std::string& texte) {
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  std::vector<std::string> lignes = Lignes(texte.substr(a, b - a));
  // ^\s*bool (_\d+)\b
  std::vector<std::string> bools;
  auto EstBool = [&](const std::string& v) {
    for (const std::string& x : bools)
      if (x == v) return true;
    return false;
  };
  for (const std::string& l : lignes) {
    size_t i = 0;
    while (i < l.size() && Blanc(l[i])) ++i;
    if (l.compare(i, 5, "bool ") != 0) continue;
    const size_t f = FinVariable(l, i + 5);
    if (f == npos || (f < l.size() && Mot(l[f]))) continue;
    const std::string v = l.substr(i + 5, f - i - 5);
    if (!EstBool(v)) bools.push_back(v);
  }
  if (bools.empty()) return texte;
  const size_t n_lignes = lignes.size();
  std::vector<size_t> fermeture(n_lignes, npos);  // close_of
  {
    std::vector<size_t> ouverts;
    for (size_t n = 0; n < n_lignes; ++n) {
      const std::string st = Strip(lignes[n]);
      if (st == "{") {
        ouverts.push_back(n);
      } else if ((st == "}" || Commence(st, "} while")) && !ouverts.empty()) {
        fermeture[ouverts.back()] = n;
        ouverts.pop_back();
      }
    }
  }
  // (?<![\w.])(_\d+)\s*=[^=] : les lignes qui écrivent chaque bool
  std::vector<std::pair<std::string, size_t>> ecrit;
  for (size_t n = 0; n < n_lignes; ++n) {
    const std::string& l = lignes[n];
    for (size_t i = 0; i < l.size();) {
      const size_t f = PasApresMotOuPoint(l, i) ? FinVariable(l, i) : npos;
      if (f == npos) {
        ++i;
        continue;
      }
      size_t k = f;
      while (k < l.size() && Blanc(l[k])) ++k;
      if (k + 1 < l.size() && l[k] == '=' && l[k + 1] != '=') {
        const std::string v = l.substr(i, f - i);
        if (EstBool(v)) ecrit.push_back({v, n});
        i = k + 2;
        continue;
      }
      ++i;
    }
  }
  auto Stable = [&](const std::string& var, size_t ouverture) {
    const size_t fin = fermeture[ouverture] == npos ? n_lignes : fermeture[ouverture];
    for (const auto& [v, k] : ecrit)
      if (v == var && ouverture < k && k < fin) return false;
    return true;
  };

  std::vector<Bloc> pile;
  bool attente = false;
  Bloc attendu{};
  std::vector<std::pair<size_t, std::pair<std::string, bool>>> dernier_si;  // last_if : retrait -> (var, val)
  int changes = 0;
  for (size_t n = 0; n < n_lignes; ++n) {
    const std::string ligne = lignes[n];
    const std::string st = Strip(ligne);
    const size_t retrait = Tete(ligne).size();
    auto Connu = [&](const std::string& v, bool& val) {
      for (size_t k = pile.size(); k-- > 0;)
        if (!pile[k].var.empty() && pile[k].var == v) {
          val = pile[k].val;
          return true;
        }
      return false;
    };
    bool connus = false;
    for (const Bloc& bl : pile) connus |= !bl.var.empty();
    std::string blancs, var;
    bool non = false;
    const bool si = LigneSi(ligne, blancs, non, var);
    bool val;
    if (si && Connu(var, val)) {
      const bool v = val != non;
      lignes[n] = blancs + (Commence(st, "else") ? "else " : "") + "if (" + (v ? "true" : "false") + ")";
      ++changes;
    }
    if (si && EstBool(var)) {
      attente = true;
      attendu = {retrait, var, !non};
      continue;
    }
    if (st == "else") {
      bool trouve = false;
      for (size_t k = 0; k < dernier_si.size(); ++k)
        if (dernier_si[k].first == retrait) {
          attente = true;
          attendu = {retrait, dernier_si[k].second.first, !dernier_si[k].second.second};
          dernier_si.erase(dernier_si.begin() + long(k));
          trouve = true;
          break;
        }
      if (trouve) continue;
    }
    if (st == "{") {
      if (attente && attendu.retrait == retrait && Stable(attendu.var, n))
        pile.push_back(attendu);
      else
        pile.push_back({retrait, {}, false});
      attente = false;
      continue;
    }
    attente = false;
    if (st == "}" || Commence(st, "} while")) {
      if (!pile.empty()) {
        const Bloc bl = pile.back();
        pile.pop_back();
        if (!bl.var.empty() && st == "}") {
          bool remplace = false;
          for (auto& d : dernier_si)
            if (d.first == bl.retrait) d.second = {bl.var, bl.val}, remplace = true;
          if (!remplace) dernier_si.push_back({bl.retrait, {bl.var, bl.val}});
        }
      }
      continue;
    }
    for (size_t k = dernier_si.size(); k-- > 0;)
      if (!(dernier_si[k].first < retrait)) dernier_si.erase(dernier_si.begin() + long(k));
    if (connus) {
      // (?<![\w.])(_\d+)(?![\w\[])(?!\s*=[^=])
      std::string neuf;
      const std::string& l = ligne;
      size_t i = 0, copie = 0;
      while (i < l.size()) {
        const size_t f = PasApresMotOuPoint(l, i) ? FinVariable(l, i) : npos;
        if (f == npos) {
          ++i;
          continue;
        }
        bool ok = !(f < l.size() && (Mot(l[f]) || l[f] == '['));
        if (ok) {
          size_t k = f;
          while (k < l.size() && Blanc(l[k])) ++k;
          if (k + 1 < l.size() && l[k] == '=' && l[k + 1] != '=') ok = false;
        }
        bool v;
        if (ok && Connu(l.substr(i, f - i), v)) {
          neuf += l.substr(copie, i - copie);
          neuf += v ? "true" : "false";
          copie = f;
        }
        i = ok ? f : i + 1;
      }
      neuf += l.substr(copie);
      if (neuf != l) {
        lignes[n] = neuf;
        ++changes;
      }
    }
  }
  if (!changes) return texte;
  return texte.substr(0, a) + Joindre(lignes) + texte.substr(b);
}

// ------------------------------------------------------------------------------------------------------------------
// sel

namespace {

bool EstAffectation(const std::string& s, size_t i) {
  if (i + 1 < s.size() && s[i + 1] == '=') return false;
  const char avant = i > 0 ? s[i - 1] : '\0';
  if (avant == '=' || avant == '!') return false;
  if (avant == '<' || avant == '>') return i > 1 && s[i - 2] == avant;
  return true;
}

bool Dans(char c, const char* ens) {
  for (; *ens; ++ens)
    if (c == *ens) return true;
  return false;
}

// _ternary_at
bool Ternaire(const std::string& s, size_t q, size_t& debut, size_t& deux_points, size_t& fin) {
  int profondeur = 0;
  long i = long(q) - 1;
  while (i >= 0) {
    const char c = s[size_t(i)];
    if (Dans(c, ")]")) {
      ++profondeur;
    } else if (Dans(c, "([")) {
      if (profondeur == 0) break;
      --profondeur;
    } else if (profondeur == 0) {
      if (Dans(c, ",;{}?:")) break;
      if (c == '=' && EstAffectation(s, size_t(i))) break;
    }
    --i;
  }
  size_t start = size_t(i + 1);
  {
    // re.match(r'\s*return\b', s[start:q])
    size_t k = start;
    while (k < q && Blanc(s[k])) ++k;
    if (k + 6 <= q && s.compare(k, 6, "return") == 0 && (k + 6 == q || !Mot(s[k + 6]))) {
      const size_t idx = s.substr(start, q - start).find("return");
      start = start + idx + 6;
    }
  }
  profondeur = 0;
  int attente = 0;
  size_t j = q + 1;
  size_t colon = npos;
  while (j < s.size()) {
    const char c = s[j];
    if (Dans(c, "([")) {
      ++profondeur;
    } else if (Dans(c, ")]")) {
      if (--profondeur < 0) return false;
    } else if (profondeur == 0) {
      if (c == '?') {
        ++attente;
      } else if (c == ':') {
        if (attente == 0) {
          colon = j;
          break;
        }
        --attente;
      } else if (Dans(c, ",;")) {
        return false;
      }
    }
    ++j;
  }
  if (colon == npos) return false;
  profondeur = 0;
  attente = 0;
  size_t k = colon + 1;
  while (k < s.size()) {
    const char c = s[k];
    if (Dans(c, "([")) {
      ++profondeur;
    } else if (Dans(c, ")]")) {
      if (profondeur == 0) break;
      --profondeur;
    } else if (profondeur == 0) {
      if (Dans(c, ",;")) break;
      if (c == '?') {
        ++attente;
      } else if (c == ':') {
        if (attente == 0) break;
        --attente;
      }
    }
    ++k;
  }
  debut = start;
  deux_points = colon;
  fin = k;
  return true;
}

const char* const kTypesSel[][2] = {
    {"float", "mix(b, a, c)"}, {"vec2", "mix(b, a, bvec2(c))"}, {"vec3", "mix(b, a, bvec3(c))"},
    {"vec4", "mix(b, a, bvec4(c))"}, {"int", "mix(b, a, c)"}, {"ivec2", "mix(b, a, bvec2(c))"},
    {"ivec3", "mix(b, a, bvec3(c))"}, {"ivec4", "mix(b, a, bvec4(c))"}, {"uint", "mix(b, a, c)"},
    {"uvec2", "mix(b, a, bvec2(c))"}, {"uvec3", "mix(b, a, bvec3(c))"}, {"uvec4", "mix(b, a, bvec4(c))"},
    {"bool", "mix(b, a, c)"}, {"bvec2", "mix(b, a, bvec2(c))"}, {"bvec3", "mix(b, a, bvec3(c))"},
    {"bvec4", "mix(b, a, bvec4(c))"}};

}  // namespace

std::string Sel(const std::string& texte) {
  int compte = 0;
  std::string sortie = SurMain(texte, [&](const std::string& corps) {
    std::vector<std::string> lignes = Lignes(corps);
    for (std::string& ligne : lignes) {
      if (ligne.find('?') == npos) continue;
      const std::string tete = ligne.substr(Tete(ligne).size());
      if (Commence(tete, "#") || Commence(tete, "//")) continue;
      int garde = 0;
      while (ligne.find('?') != npos && garde < 400) {
        ++garde;
        bool fait = false;
        for (size_t q = ligne.find('?'); q != npos; q = ligne.find('?', q + 1)) {
          size_t debut, colon, fin;
          if (!Ternaire(ligne, q, debut, colon, fin)) continue;
          const std::string cond = ligne.substr(debut, q - debut), x = ligne.substr(q + 1, colon - q - 1),
                            y = ligne.substr(colon + 1, fin - colon - 1);
          if (cond.find('?') != npos || x.find('?') != npos || y.find('?') != npos) continue;
          const std::string lead = Tete(cond);
          const std::string trail = y.substr(RStrip(y).size());
          ligne = ligne.substr(0, debut) + lead + "dk_sel(" + Strip(cond) + ", " + Strip(x) + ", " + Strip(y) + ")" +
                  trail + ligne.substr(fin);
          ++compte;
          fait = true;
          break;
        }
        if (!fait) break;
      }
    }
    return Joindre(lignes);
  });
  if (compte) {
    std::string aides;
    for (const auto& t : kTypesSel)
      aides += std::string(t[0]) + " dk_sel(bool c, " + t[0] + " a, " + t[0] + " b) { return " + t[1] + "; }\n";
    sortie = AvantMain(sortie, aides);
  }
  return sortie;
}

// ------------------------------------------------------------------------------------------------------------------
// ifmerge

namespace {

struct SiVar {
  size_t debut, fin;  // m.start() (le \n), m.end() (après la {)
  std::string retrait;
  bool non;
  std::string var;
};

// \n([ \t]*)if \((!?)(_\d+)\)\n\1\{ à p
bool SiVarA(const std::string& b, size_t p, SiVar& m) {
  if (p >= b.size() || b[p] != '\n') return false;
  size_t i = p + 1;
  while (i < b.size() && (b[i] == ' ' || b[i] == '\t')) ++i;
  const std::string retrait = b.substr(p + 1, i - p - 1);
  if (b.compare(i, 4, "if (") != 0) return false;
  i += 4;
  const bool non = i < b.size() && b[i] == '!';
  if (non) ++i;
  const size_t f = FinVariable(b, i);
  if (f == npos || b.compare(f, 2, ")\n") != 0) return false;
  const std::string var = b.substr(i, f - i);
  size_t k = f + 2;
  if (b.compare(k, retrait.size(), retrait) != 0) return false;
  k += retrait.size();
  if (k >= b.size() || b[k] != '{') return false;
  m = {p, k + 1, retrait, non, var};
  return true;
}

bool ChercherSiVar(const std::string& b, size_t pos, SiVar& m) {
  for (size_t p = b.find('\n', pos); p != npos; p = b.find('\n', p + 1))
    if (SiVarA(b, p, m)) return true;
  return false;
}

// _if_end
bool FinSi(const std::string& b, const SiVar& m, std::string& alors, bool& a_sinon, std::string& sinon, size_t& fin) {
  const size_t ouvre = m.fin - 1;
  const size_t ferme = Fermante(b, ouvre, '{', '}');
  if (ferme == npos) return false;
  alors = b.substr(ouvre + 1, ferme - ouvre - 1);
  const std::string motif = "\n" + m.retrait + "else\n" + m.retrait + "{";
  if (b.compare(ferme + 1, motif.size(), motif) != 0) {
    a_sinon = false;
    sinon.clear();
    fin = ferme + 1;
    return true;
  }
  const size_t eo = ferme + motif.size();
  const size_t ec = Fermante(b, eo, '{', '}');
  if (ec == npos) return false;
  a_sinon = true;
  sinon = b.substr(eo + 1, ec - eo - 1);
  fin = ec + 1;
  return true;
}

// \n([ \t]*)(?:float|int|uint|bool|[biu]?vec[234]|mat[234]) _\d+; à `at` : sa fin et son retrait.
bool DeclarationSeule(const std::string& b, size_t at, std::string& retrait, size_t& fin) {
  if (at >= b.size() || b[at] != '\n') return false;
  size_t i = at + 1;
  while (i < b.size() && (b[i] == ' ' || b[i] == '\t')) ++i;
  size_t j = i;
  while (j < b.size() && b[j] != ' ' && Mot(b[j])) ++j;
  const std::string type = b.substr(i, j - i);
  static const char* const kTypes[] = {"float", "int",   "uint",  "bool",  "vec2",  "vec3",  "vec4",
                                       "bvec2", "bvec3", "bvec4", "ivec2", "ivec3", "ivec4", "uvec2",
                                       "uvec3", "uvec4", "mat2",  "mat3",  "mat4"};
  bool ok = false;
  for (const char* t : kTypes) ok |= type == t;
  if (!ok || j >= b.size() || b[j] != ' ') return false;
  const size_t f = FinVariable(b, j + 1);
  if (f == npos || f >= b.size() || b[f] != ';') return false;
  retrait = b.substr(at + 1, i - at - 1);
  fin = f + 1;
  return true;
}

// \bvar\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)
bool Ecrit(const std::string& s, const std::string& var) {
  for (size_t p = s.find(var); p != npos; p = s.find(var, p + 1)) {
    if (p > 0 && Mot(s[p - 1])) continue;
    size_t k = p + var.size();
    while (k < s.size() && Blanc(s[k])) ++k;
    auto Egal = [&](size_t e) { return e < s.size() && s[e] == '=' && !(e + 1 < s.size() && s[e + 1] == '='); };
    if (k < s.size() && Dans(s[k], "-+*/%&|^") && Egal(k + 1)) return true;
    if (k + 1 < s.size() && (s.compare(k, 2, "<<") == 0 || s.compare(k, 2, ">>") == 0) && Egal(k + 2)) return true;
    if (Egal(k)) return true;
  }
  return false;
}

}  // namespace

std::string IfMerge(const std::string& texte) {
  return SurMain(texte, [](std::string b) {
    size_t pos = 0;
    for (;;) {
      SiVar m;
      if (!ChercherSiVar(b, pos, m)) return b;
      std::string alors1, sinon1;
      bool a_sinon1;
      size_t fin1;
      if (!FinSi(b, m, alors1, a_sinon1, sinon1, fin1)) {
        pos = m.fin;
        continue;
      }
      size_t at = fin1;
      std::vector<std::string> decls;
      for (;;) {
        std::string r;
        size_t f;
        if (!DeclarationSeule(b, at, r, f) || r != m.retrait) break;
        decls.push_back(Strip(b.substr(at + 1, f - at - 1)));
        at = f;
      }
      SiVar m2;
      if (!SiVarA(b, at, m2) || m2.retrait != m.retrait || m2.non != m.non || m2.var != m.var ||
          Ecrit(alors1, m.var) || (a_sinon1 && Ecrit(sinon1, m.var))) {
        pos = m.fin;
        continue;
      }
      std::string alors2, sinon2;
      bool a_sinon2;
      size_t fin2;
      if (!FinSi(b, m2, alors2, a_sinon2, sinon2, fin2)) {
        pos = m.fin;
        continue;
      }
      const std::string& ind = m.retrait;
      std::string fusion;
      for (const std::string& d : decls) fusion += "\n" + ind + d;
      fusion += "\n" + ind + "if (" + (m.non ? "!" : "") + m.var + ")\n" + ind + "{" + RStrip(alors1) + RStrip(alors2) +
                "\n" + ind + "}";
      if (a_sinon1 || a_sinon2)
        fusion += "\n" + ind + "else\n" + ind + "{" + RStrip(sinon1) + RStrip(sinon2) + "\n" + ind + "}";
      b = b.substr(0, m.debut) + fusion + b.substr(fin2);
      pos = m.debut;
    }
  });
}

// ------------------------------------------------------------------------------------------------------------------
// ds2-nx (2026-11-19): the PC package's other passes (tools/deko3d_glsl_opt.py), the same text for the same input
// (checked shader by shader against the script over the chain's 1,484 shaders). In English from here on.

namespace {

// (?<![\w.])name\b at p
bool NameAt(const std::string& s, size_t p, const std::string& name) {
  if (s.compare(p, name.size(), name) != 0 || !PasApresMotOuPoint(s, p)) return false;
  const size_t f = p + name.size();
  return f >= s.size() || !Mot(s[f]);
}

// re.sub(r'(?<![\w.])name\b', repl, s)
std::string ReplaceName(const std::string& s, const std::string& name, const std::string& repl) {
  std::string out;
  size_t from = 0;
  for (size_t p = s.find(name); p != npos; p = s.find(name, p + 1)) {
    if (p < from || !NameAt(s, p, name)) continue;
    out.append(s, from, p - from);
    out += repl;
    from = p + name.size();
  }
  out.append(s, from, npos);
  return out;
}

// ^layout\(location = (\d+)\) in (\w+) (\w+);$ on a line: (location, type, name).
bool InputLine(const std::string& l, int& location, std::string& type, std::string& name) {
  static constexpr char kHead[] = "layout(location = ";
  if (!Commence(l, kHead)) return false;
  size_t i = sizeof(kHead) - 1, j = i;
  while (j < l.size() && Chiffre(l[j])) ++j;
  if (j == i || l.compare(j, 5, ") in ") != 0) return false;
  long v = 0;
  for (size_t k = i; k < j; ++k) v = v * 10 + (l[k] - '0'), v = v > 100000 ? 100000 : v;
  size_t t = j + 5, u = t;
  while (u < l.size() && Mot(l[u])) ++u;
  if (u == t || u >= l.size() || l[u] != ' ') return false;
  size_t n = u + 1, w = n;
  while (w < l.size() && Mot(l[w])) ++w;
  if (w == n || w + 1 != l.size() || l[w] != ';') return false;
  location = int(v);
  type = l.substr(t, u - t);
  name = l.substr(n, w - n);
  return true;
}

// The ([^;]*) of each match of ^\s*name = ([^;]*);$ (re.M), in order.
std::vector<std::string> ZeroWrites(const std::string& c, const std::string& name) {
  std::vector<std::string> r;
  size_t resume = 0;
  for (size_t p = 0; p <= c.size();) {
    if (p >= resume && (p == 0 || c[p - 1] == '\n')) {
      size_t i = p;
      while (i < c.size() && Blanc(c[i])) ++i;
      if (c.compare(i, name.size(), name) == 0 && c.compare(i + name.size(), 3, " = ") == 0) {
        const size_t v = i + name.size() + 3;
        const size_t sc = c.find(';', v);
        if (sc != npos && (sc + 1 == c.size() || c[sc + 1] == '\n')) {
          r.push_back(c.substr(v, sc - v));
          resume = sc + 1;
          p = sc + 1;
          continue;
        }
      }
    }
    const size_t nl = c.find('\n', p);
    if (nl == npos) break;
    p = nl + 1;
  }
  return r;
}

// ^(?:(?:vec[234])\()?0\.0\)?$
bool ZeroValue(const std::string& s) {
  size_t i = 0;
  if (s.size() >= 5 && s.compare(0, 3, "vec") == 0 && s[3] >= '2' && s[3] <= '4' && s[4] == '(') i = 5;
  if (s.compare(i, 3, "0.0") != 0) return false;
  i += 3;
  if (i < s.size() && s[i] == ')') ++i;
  return i == s.size();
}

// _split_args
std::vector<std::string> SplitArgs(const std::string& t) {
  std::vector<std::string> out;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < t.size(); ++i) {
    const char c = t[i];
    if (c == '(' || c == '[') {
      ++depth;
    } else if (c == ')' || c == ']') {
      --depth;
    } else if (c == ',' && depth == 0) {
      out.push_back(t.substr(start, i - start));
      start = i + 1;
    }
  }
  out.push_back(t.substr(start));
  return out;
}

// _unparen
std::string Unparen(std::string e) {
  e = Strip(e);
  while (!e.empty() && e[0] == '(' && Fermante(e, 0, '(', ')') == e.size() - 1) e = Strip(e.substr(1, e.size() - 2));
  return e;
}

bool SkipWs3(const std::string& s, size_t& k) {  // body[k] in ' \t\n'
  while (k < s.size() && (s[k] == ' ' || s[k] == '\t' || s[k] == '\n')) ++k;
  return k < s.size();
}

// re.match(r'\s*while\s*\(' + (onlyFalse ? r'\s*false\s*' : r'[^;]*') + r'\)\s*;', s[at:]): the match's length or npos.
size_t WhileTail(const std::string& s, size_t at, bool onlyFalse) {
  size_t i = at;
  while (i < s.size() && Blanc(s[i])) ++i;
  if (s.compare(i, 5, "while") != 0) return npos;
  i += 5;
  while (i < s.size() && Blanc(s[i])) ++i;
  if (i >= s.size() || s[i] != '(') return npos;
  ++i;
  if (onlyFalse) {
    while (i < s.size() && Blanc(s[i])) ++i;
    if (s.compare(i, 5, "false") != 0) return npos;
    i += 5;
    while (i < s.size() && Blanc(s[i])) ++i;
    if (i >= s.size() || s[i] != ')') return npos;
    ++i;
    while (i < s.size() && Blanc(s[i])) ++i;
    if (i >= s.size() || s[i] != ';') return npos;
    return i + 1 - at;
  }
  // [^;]* then \)\s*; : the last non-space character before the first ';' is the ')'.
  const size_t sc = s.find(';', i);
  if (sc == npos) return npos;
  size_t t = sc;
  while (t > i && Blanc(s[t - 1])) --t;
  if (t == i || s[t - 1] != ')') return npos;
  return sc + 1 - at;
}

// Word w at p with \b on both sides (in the whole text).
bool WordAt(const std::string& s, size_t p, const char* w) {
  const size_t n = std::char_traits<char>::length(w);
  if (s.compare(p, n, w) != 0) return false;
  if (p > 0 && Mot(s[p - 1])) return false;
  return p + n >= s.size() || !Mot(s[p + n]);
}

// _statements: the top-level statements of a block's text, or false when it has one this does not parse.
bool Statements(const std::string& body, std::vector<std::pair<size_t, size_t>>& out) {
  out.clear();
  size_t i = 0;
  const size_t n = body.size();
  for (;;) {
    if (!SkipWs3(body, i)) return true;
    if (body[i] == '{') {
      const size_t j = Fermante(body, i, '{', '}');
      if (j == npos) return false;
      out.push_back({i, j + 1});
      i = j + 1;
      continue;
    }
    // (if|for|while|switch)\s*\(
    const char* kw = nullptr;
    for (const char* w : {"if", "for", "while", "switch"}) {
      const size_t l = std::char_traits<char>::length(w);
      if (body.compare(i, l, w) != 0) continue;
      size_t k = i + l;
      while (k < n && Blanc(body[k])) ++k;
      if (k < n && body[k] == '(') {
        kw = w;
        break;
      }
    }
    if (kw) {
      size_t p0 = i + std::char_traits<char>::length(kw);
      while (body[p0] != '(') ++p0;
      const size_t p1 = Fermante(body, p0, '(', ')');
      if (p1 == npos) return false;
      size_t k = p1 + 1;
      if (!SkipWs3(body, k) || body[k] != '{') return false;
      size_t e = Fermante(body, k, '{', '}');
      if (e == npos) return false;
      size_t end = e + 1;
      if (kw[0] == 'i' && kw[1] == 'f') {
        // \s*else\b
        auto Else = [&](size_t at, size_t& after) {
          size_t q = at;
          while (q < n && Blanc(body[q])) ++q;
          if (body.compare(q, 4, "else") != 0 || (q + 4 < n && Mot(body[q + 4]))) return false;
          after = q + 4;
          return true;
        };
        size_t after;
        while (Else(end, after)) {
          k = after;
          SkipWs3(body, k);
          if (body.compare(k, 2, "if") == 0) {
            const size_t q0 = body.find('(', k);
            if (q0 == npos) return false;
            const size_t q1 = Fermante(body, q0, '(', ')');
            k = q1 == npos ? 0 : q1 + 1;
            SkipWs3(body, k);
          }
          if (k >= n || body[k] != '{') return false;
          e = Fermante(body, k, '{', '}');
          if (e == npos) return false;
          end = e + 1;
        }
      }
      out.push_back({i, end});
      i = end;
      continue;
    }
    if (body.compare(i, 2, "do") == 0) {
      size_t k = i + 2;
      while (k < n && Blanc(body[k])) ++k;
      if (k < n && body[k] == '{') {
        const size_t e = Fermante(body, k, '{', '}');
        if (e == npos) return false;
        const size_t w = WhileTail(body, e + 1, false);
        if (w == npos) return false;
        out.push_back({i, e + 1 + w});
        i = e + 1 + w;
        continue;
      }
    }
    int depth = 0;
    size_t j = i;
    while (j < n) {
      const char c = body[j];
      if (c == '(' || c == '[') {
        ++depth;
      } else if (c == ')' || c == ']') {
        --depth;
      } else if (c == '{') {
        return false;
      } else if (c == ';' && depth == 0) {
        break;
      }
      ++j;
    }
    if (j >= n) return false;
    out.push_back({i, j + 1});
    i = j + 1;
  }
}

// _breaks_outside_loops
int BreaksOutsideLoops(const std::string& t) {
  int found = 0;
  size_t i = 0;
  static const char* const kWords[] = {"break", "continue", "do", "for", "while", "switch"};
  for (;;) {
    size_t k = npos;
    const char* w = nullptr;
    for (size_t p = i; p < t.size() && k == npos; ++p) {
      if (p > 0 && Mot(t[p - 1])) continue;
      for (const char* x : kWords) {
        if (WordAt(t, p, x)) {
          k = p;
          w = x;
          break;
        }
      }
    }
    if (k == npos) return found;
    const std::string word = w;
    if (word == "break" || word == "continue") {
      ++found;
      i = k + word.size();
      continue;
    }
    const size_t b = t.find('{', k);
    if (b == npos) return found + 1;
    const size_t e = Fermante(t, b, '{', '}');
    if (e == npos) return found + 1;
    i = e + 1;
    if (word == "do") {
      const size_t wm = WhileTail(t, i, false);
      if (wm != npos) i += wm;
    }
  }
}

// pass_dowhile's convert: the do { } while(false)'s inside as nested if / else, or false.
bool DoWhileConvert(const std::string& body, std::string& result) {
  std::vector<std::pair<size_t, size_t>> stmts;
  if (!Statements(body, stmts)) return false;
  struct Piece {
    int kind;  // 0 stmt, 1 exit, 2 end
    std::string val, ind, cond, head;
  };
  std::vector<Piece> pieces;
  for (size_t idx = 0; idx < stmts.size(); ++idx) {
    const auto [a, b] = stmts[idx];
    const std::string st = body.substr(a, b - a);
    const size_t nl = a == 0 ? npos : body.rfind('\n', a - 1);
    const size_t ls = nl == npos ? 0 : nl + 1;
    const std::string pre = body.substr(ls, a - ls);
    const std::string ind = Strip(pre).empty() ? pre : std::string();
    const bool last = idx == stmts.size() - 1;
    if (Strip(st) == "break;") {
      if (!last) return false;
      pieces.push_back({2, {}, {}, {}, {}});
      continue;
    }
    if (Commence(st, "if")) {
      const size_t p0 = st.find('(');
      const size_t p1 = p0 == npos ? npos : Fermante(st, p0, '(', ')');
      if (p1 != npos) {
        const size_t k = st.find('{', p1);
        const size_t e = k == npos ? npos : Fermante(st, k, '{', '}');
        if (e != npos) {
          const std::string inner = st.substr(k + 1, e - k - 1);
          const std::string rest = Strip(st.substr(e + 1));
          std::vector<std::pair<size_t, size_t>> is;
          if (Statements(inner, is) && !is.empty() &&
              Strip(inner.substr(is.back().first, is.back().second - is.back().first)) == "break;" && rest.empty()) {
            const std::string head = inner.substr(0, is.back().first);
            if (BreaksOutsideLoops(head)) return false;
            pieces.push_back({1, {}, ind, st.substr(0, p1 + 1), head});
            continue;
          }
        }
      }
    }
    if (BreaksOutsideLoops(st)) return false;
    pieces.push_back({0, ind + st, {}, {}, {}});
  }
  for (size_t i = 0; i + 1 < pieces.size(); ++i)
    if (pieces[i].kind == 2) return false;
  std::string out;
  for (size_t i = pieces.size(); i-- > 0;) {
    const Piece& p = pieces[i];
    if (p.kind == 2) continue;
    if (p.kind == 0) {
      out = p.val + "\n" + out;
    } else {
      out = p.ind + p.cond + "\n" + p.ind + "{" + RStrip(p.head) + "\n" + p.ind + "}\n" + p.ind + "else\n" + p.ind +
            "{\n" + out + p.ind + "}\n";
    }
  }
  result = std::move(out);
  return true;
}

// \n([ \t]*)do\n\1\{ from pos: its start, its end (after the {) and its indent.
bool FindDo(const std::string& b, size_t pos, size_t& start, size_t& end, std::string& ind) {
  for (size_t p = b.find('\n', pos); p != npos; p = b.find('\n', p + 1)) {
    size_t i = p + 1;
    while (i < b.size() && (b[i] == ' ' || b[i] == '\t')) ++i;
    if (b.compare(i, 3, "do\n") != 0) continue;
    const std::string in = b.substr(p + 1, i - p - 1);
    const size_t k = i + 3;
    if (b.compare(k, in.size(), in) != 0 || k + in.size() >= b.size() || b[k + in.size()] != '{') continue;
    start = p;
    end = k + in.size() + 1;
    ind = in;
    return true;
  }
  return false;
}

}  // namespace

std::string VsZero(const std::string& texte) {
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  const std::string body = texte.substr(a, b - a);
  uint64_t mask = 0;
  for (const std::string& l : Lignes(texte)) {
    int loc;
    std::string name;
    if (!LigneSortie(l, loc, name) || loc >= 32) continue;
    const auto writes = ZeroWrites(body, name);
    if (Usages(body, name) == 1 && writes.size() == 1 && ZeroValue(Strip(writes[0]))) mask |= 1ull << loc;
  }
  if (!mask) return texte;
  std::vector<std::string> lines = Lignes(texte);
  char line[48];
  std::snprintf(line, sizeof(line), "// banjo-vszero=0x%llx", static_cast<unsigned long long>(mask));
  lines.insert(lines.begin() + 1, line);
  return Joindre(lines);
}

std::string PsZero(const std::string& texte) {
  struct In {
    int loc;
    std::string type, name;
  };
  std::vector<In> ins;
  for (const std::string& l : Lignes(texte)) {
    In in;
    if (InputLine(l, in.loc, in.type, in.name) && in.loc < 32) ins.push_back(in);
  }
  if (ins.empty()) return texte;
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  std::string body = texte.substr(a, b - a);
  std::string macros;
  for (const In& in : ins) {
    if (!Usages(body, in.name)) continue;
    body = ReplaceName(body, in.name, "DK_IN_" + in.name);
    macros += "#define DK_IN_" + in.name + " (((g_banjoPsZeroIn & " + std::to_string(1ull << in.loc) + "u) != 0u) ? " +
              in.type + "(0.0) : " + in.name + ")\n";
  }
  if (macros.empty()) return texte;
  return AvantMain(texte.substr(0, a) + body + texte.substr(b),
                   "#ifndef SPIRV_CROSS_CONSTANT_ID_906\n#define SPIRV_CROSS_CONSTANT_ID_906 0u\n#endif\n"
                   "const uint g_banjoPsZeroIn = SPIRV_CROSS_CONSTANT_ID_906;\n" +
                       macros);
}

std::string Bool01(const std::string& texte) {
  static const char* const kForms[][3] = {
      {"1.0", "0.0", "float(@)"}, {"0.0", "1.0", "float(!(@))"}, {"1u", "0u", "uint(@)"}, {"0u", "1u", "uint(!(@))"},
      {"1", "0", "int(@)"},       {"0", "1", "int(!(@))"},       {"true", "false", "(@)"}, {"false", "true", "(!(@))"}};
  return SurMain(texte, [](const std::string& corps) {
    std::vector<std::string> lines = Lignes(corps);
    for (std::string& line : lines) {
      if (line.find('?') == npos) continue;
      for (int guard = 0; guard < 200; ++guard) {
        bool done = false;
        std::vector<size_t> qs;
        for (size_t q = line.find('?'); q != npos; q = line.find('?', q + 1)) qs.push_back(q);
        for (size_t q : qs) {
          size_t start, colon, end;
          if (!Ternaire(line, q, start, colon, end)) continue;
          const std::string cond = line.substr(start, q - start);
          const std::string x = Strip(line.substr(q + 1, colon - q - 1));
          const std::string yraw = line.substr(colon + 1, end - colon - 1);
          const std::string y = Strip(yraw);
          const char* form = nullptr;
          for (const auto& f : kForms)
            if (x == f[0] && y == f[1]) form = f[2];
          if (!form || cond.find('?') != npos) continue;
          std::string made = form;
          made.replace(made.find('@'), 1, Strip(cond));
          line = line.substr(0, start) + Tete(cond) + made + yraw.substr(RStrip(yraw).size()) + line.substr(end);
          done = true;
          break;
        }
        if (!done) break;
      }
    }
    return Joindre(lines);
  });
}

std::string AlphaMask(const std::string& texte) {
  static const std::string kHead =
      "!(dk_sel((DK_ALPHA_FUNC == 0u), false, (dk_sel((DK_ALPHA_FUNC == 1u), (";
  // ALPHA_CMP_RE on the chain (inner): (A, B), or false.
  auto Chain = [](const std::string& inner, std::string& A, std::string& B) {
    static const std::string kStart = "(dk_sel((DK_ALPHA_FUNC == 0u), false, (dk_sel((DK_ALPHA_FUNC == 1u), (";
    if (!Commence(inner, kStart.c_str())) return false;
    size_t i = kStart.size(), j = i;
    while (j < inner.size() && !Blanc(inner[j])) ++j;
    if (j == i || inner.compare(j, 3, " < ") != 0) return false;
    A = inner.substr(i, j - i);
    const size_t k = j + 3;
    size_t r = k;
    while (r < inner.size() && !Blanc(inner[r])) ++r;
    if (r < k + 3 || inner.compare(r - 2, 2, "),") != 0 || r >= inner.size() || inner[r] != ' ') return false;
    B = inner.substr(k, r - 2 - k);
    const std::string rest = "), (dk_sel((DK_ALPHA_FUNC == 2u), (" + A + " == " + B +
                             "), (dk_sel((DK_ALPHA_FUNC == 3u), (" + A + " <= " + B +
                             "), (dk_sel((DK_ALPHA_FUNC == 4u), (" + A + " > " + B +
                             "), (dk_sel((DK_ALPHA_FUNC == 5u), (" + A + " != " + B +
                             "), (dk_sel((DK_ALPHA_FUNC == 6u), (" + A + " >= " + B + "), true))";
    if (inner.compare(r - 2, rest.size(), rest) != 0) return false;
    for (size_t t = r - 2 + rest.size(); t < inner.size(); ++t)
      if (inner[t] != ')') return false;
    return true;
  };
  std::string out;
  size_t pos = 0;
  int n = 0;
  for (;;) {
    const size_t at = texte.find(kHead, pos);
    if (at == npos) {
      out.append(texte, pos, npos);
      break;
    }
    const size_t close = Fermante(texte, at + 1, '(', ')');
    std::string A, B;
    const std::string inner = close == npos ? std::string() : texte.substr(at + 1, close - at);
    if (close == npos || !Chain(inner, A, B)) {
      out.append(texte, pos, at + 1 - pos);
      pos = at + 1;
      continue;
    }
    out.append(texte, pos, at - pos);
    // ds2-nx: the console chain's name of the shared constants (glslang's g_UboShared_1, the PC package's
    // g_UboShared), as DK_ALPHA_FUNC reads it.
    out += "!((g_banjoAlphaFunc != 0u) ? " + inner + " : dk_alpha_pass(g_UboShared_1.v[34].w, " + A + ", " + B + "))";
    pos = close + 1;
    ++n;
  }
  if (!n) return texte;
  return AvantMain(out,
                   "bool dk_alpha_pass(uint f, float a, float r)\n{\n"
                   "    // D3D compare functions are a mask: 1 less, 2 equal, 4 greater (0 never, 7 always); with a NaN only\n"
                   "    // not-equal (5) and always (7) pass.\n"
                   "    uint m = mix(mix(mix(5u, 2u, a == r), 4u, a > r), 1u, a < r);\n"
                   "    return mix((f & m) != 0u, (f & 5u) == 5u, m == 5u);\n}\n");
}

std::string DoWhile(const std::string& texte) {
  return SurMain(texte, [](std::string b) {
    size_t pos = 0;
    for (;;) {
      size_t ms, me;
      std::string ind;
      if (!FindDo(b, pos, ms, me, ind)) return b;
      const size_t open_i = me - 1;
      const size_t close_i = Fermante(b, open_i, '{', '}');
      if (close_i == npos) return b;
      const size_t wm = WhileTail(b, close_i + 1, true);
      if (wm == npos) {
        pos = me;
        continue;
      }
      const std::string inner = b.substr(open_i + 1, close_i - open_i - 1);
      if (inner.find("continue") != npos && BreaksOutsideLoops(inner)) {
        bool word = false;
        for (size_t p = inner.find("continue"); p != npos && !word; p = inner.find("continue", p + 1))
          word = WordAt(inner, p, "continue");
        if (word) {
          pos = me;
          continue;
        }
      }
      std::string made;
      if (!DoWhileConvert(inner, made)) {
        pos = me;
        continue;
      }
      b = b.substr(0, ms) + "\n" + ind + "{\n" + made + ind + "}" + b.substr(close_i + 1 + wm);
      pos = ms;
    }
  });
}

std::string SelSame(const std::string& texte) {
  return SurMain(texte, [](std::string b) {
    bool changed = true;
    while (changed) {
      changed = false;
      std::string out;
      size_t pos = 0;
      for (size_t s = b.find("dk_sel("); s != npos; s = b.find("dk_sel(", s + 1)) {
        if (s > 0 && Mot(b[s - 1])) continue;  // \b
        if (s < pos) continue;
        const size_t o = s + 6;
        const size_t c = Fermante(b, o, '(', ')');
        if (c == npos) continue;
        const std::vector<std::string> args = SplitArgs(b.substr(o + 1, c - o - 1));
        if (args.size() != 3) continue;
        const std::string cond = Strip(args[0]);
        std::vector<std::string> made = args;
        for (int k = 1; k <= 2; ++k) {
          const std::string inner = Unparen(args[size_t(k)]);
          if (Commence(inner, "dk_sel(") && Fermante(inner, 6, '(', ')') == inner.size() - 1) {
            const std::vector<std::string> ia = SplitArgs(inner.substr(7, inner.size() - 8));
            if (ia.size() == 3 && Strip(ia[0]) == cond) made[size_t(k)] = " (" + Strip(ia[size_t(k)]) + ")";
          }
        }
        if (made != args) {
          out.append(b, pos, s - pos);
          out += "dk_sel(" + made[0] + "," + made[1] + "," + made[2] + ")";
          pos = c + 1;
          changed = true;
        }
      }
      if (changed) {
        out.append(b, pos, npos);
        b = std::move(out);
      }
    }
    return b;
  });
}

std::string DeadComp(const std::string& texte) {
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  std::vector<std::string> lines = Lignes(texte.substr(a, b - a));
  int count = 0;
  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& ln = lines[i];
    // ^([ \t]*)vec([234]) (_\d+) = vec\2\((.*)\);$
    size_t p = 0;
    while (p < ln.size() && (ln[p] == ' ' || ln[p] == '\t')) ++p;
    const std::string ind = ln.substr(0, p);
    if (ln.compare(p, 3, "vec") != 0 || p + 4 >= ln.size() || ln[p + 3] < '2' || ln[p + 3] > '4' || ln[p + 4] != ' ')
      continue;
    const char dim = ln[p + 3];
    const size_t vf = FinVariable(ln, p + 5);
    if (vf == npos) continue;
    const std::string x = ln.substr(p + 5, vf - p - 5);
    const std::string mid = std::string(" = vec") + dim + "(";
    if (ln.compare(vf, mid.size(), mid) != 0) continue;
    const size_t g4 = vf + mid.size();
    if (ln.size() < g4 + 2 || ln.compare(ln.size() - 2, 2, ");") != 0) continue;
    const int n = dim - '0';
    std::vector<std::string> args = SplitArgs(ln.substr(g4, ln.size() - 2 - g4));
    if (int(args.size()) != n) continue;
    auto Mentions = [&](const std::string& s) {
      for (size_t q = s.find(x); q != npos; q = s.find(x, q + 1))
        if (NameAt(s, q, x)) return true;
      return false;
    };
    bool dead[4] = {};
    for (size_t j = i + 1; j < lines.size(); ++j) {
      const std::string& lj = lines[j];
      const std::string sj = Strip(lj);
      if (sj.empty()) continue;
      if (!Commence(lj, ind.c_str()) || (lj.size() > ind.size() && (lj[ind.size()] == ' ' || lj[ind.size()] == '\t')) ||
          sj == "{" || sj == "}")
        break;
      // ^[ \t]*x\.([xyzw]) = (.*);$
      size_t q = 0;
      while (q < lj.size() && (lj[q] == ' ' || lj[q] == '\t')) ++q;
      const size_t dot = q + x.size(), v = dot + 5;  // v: the right side's start
      if (lj.size() >= v + 1 && lj.compare(q, x.size(), x) == 0 && lj[dot] == '.' &&
          std::strchr("xyzw", lj[dot + 1]) != nullptr && lj.compare(dot + 2, 3, " = ") == 0 && lj.back() == ';') {
        const std::string rhs = lj.substr(v, lj.size() - 1 - v);
        if (!Mentions(rhs)) {
          const int c = int(std::strchr("xyzw", lj[dot + 1]) - "xyzw");
          if (c < n) dead[c] = true;
          continue;
        }
      }
      if (Mentions(lj)) break;
    }
    int made = 0;
    for (int c = 0; c < n; ++c) {
      if (!dead[c] || Strip(args[size_t(c)]) == "0.0") continue;
      args[size_t(c)] = c ? " 0.0" : "0.0";
      ++made;
    }
    if (!made) continue;
    std::string l2 = ind + "vec" + dim + " " + x + " = vec" + dim + "(";
    for (size_t k = 0; k < args.size(); ++k) l2 += (k ? "," : "") + args[k];
    lines[i] = l2 + ");";
    count += made;
  }
  if (!count) return texte;
  return texte.substr(0, a) + Joindre(lines) + texte.substr(b);
}

std::string Txq(const std::string& texte) {
  if (texte.find("textureSize(") == npos || texte.find("g_banjoTxq") != npos) return texte;
  // uniform (\w+) dk_tex_b(\d+);
  std::vector<std::pair<std::string, std::string>> types;  // binding digits -> type (the last one wins)
  for (size_t p = texte.find("uniform "); p != npos; p = texte.find("uniform ", p + 1)) {
    size_t j = p + 8, k = j;
    while (k < texte.size() && Mot(texte[k])) ++k;
    if (k == j || texte.compare(k, 9, " dk_tex_b") != 0) continue;
    size_t d = k + 9, e = d;
    while (e < texte.size() && Chiffre(texte[e])) ++e;
    if (e == d || e >= texte.size() || texte[e] != ';') continue;
    types.push_back({texte.substr(d, e - d), texte.substr(j, k - j)});
  }
  auto TypeOf = [&](const std::string& b) {
    std::string t;
    for (const auto& [k, v] : types)
      if (k == b) t = v;
    return t;
  };
  size_t a, bb;
  if (!CorpsMain(texte, a, bb)) return texte;
  const std::string body0 = texte.substr(a, bb - a);
  uint64_t mask = 0;
  std::string body;
  size_t from = 0;
  static const std::string kQ = "textureSize(dk_tex_b";
  for (size_t p = body0.find(kQ); p != npos; p = body0.find(kQ, p + 1)) {
    if (p < from) continue;
    size_t d = p + kQ.size(), e = d;
    while (e < body0.size() && Chiffre(body0[e])) ++e;
    if (e == d || body0.compare(e, 4, ", 0)") != 0) continue;
    const std::string bnd = body0.substr(d, e - d);
    const std::string q = body0.substr(p, e + 4 - p);
    const std::string t = TypeOf(bnd);
    const char* vec = nullptr;
    const char* comps = nullptr;
    if (t == "sampler2D" || t == "samplerCube") vec = "ivec2", comps = "xy";
    if (t == "sampler2DArray" || t == "sampler3D") vec = "ivec3", comps = "xyz";
    body.append(body0, from, p - from);
    from = e + 4;
    const long long value = bnd.size() > 12 ? (1ll << 40) : std::stoll(bnd);  // int(b)
    if (!vec || value >= 32) {
      body += q;
      continue;
    }
    mask |= 1ull << value;
    const std::string c = std::string(vec) + "(g_UboTexSize.v[" + bnd + "u]." + comps + ")";
    body += "((g_banjoTxq == 1u) ? " + c + " : ((g_banjoTxq == 2u) ? dk_txq_check(" + c + ", " + q + ") : " + q + "))";
  }
  body.append(body0, from, npos);
  if (!mask) return texte;
  if (texte.find("out_var_SV_Target0") != npos)
    body = RStrip(body) + "\n    if (g_banjoTxq == 2u && g_dkTxqBad)\n    {\n        out_var_SV_Target0 = vec4(1.0, 0.0, 1.0, 1.0);\n    }\n";
  std::string t = AvantMain(texte.substr(0, a) + body + texte.substr(bb),
                            "#ifndef SPIRV_CROSS_CONSTANT_ID_908\n#define SPIRV_CROSS_CONSTANT_ID_908 1u\n#endif\n"
                            "const uint g_banjoTxq = SPIRV_CROSS_CONSTANT_ID_908;\n"
                            "layout(binding = 3, std140) uniform type_DkTexSize\n{\n    uvec4 v[64];\n} g_UboTexSize;\n"
                            "bool g_dkTxqBad = false;\n"
                            "ivec2 dk_txq_check(ivec2 c, ivec2 q) { g_dkTxqBad = g_dkTxqBad || any(notEqual(c, q)); return q; }\n"
                            "ivec3 dk_txq_check(ivec3 c, ivec3 q) { g_dkTxqBad = g_dkTxqBad || any(notEqual(c, q)); return q; }\n");
  // ^// banjo-dk [^\n]* (the first): ubo=0x.. | 8, then txq=0x<mask>.
  for (size_t p = t.find("// banjo-dk "); p != npos; p = t.find("// banjo-dk ", p + 1)) {
    if (p > 0 && t[p - 1] != '\n') continue;
    const size_t e = t.find('\n', p);
    std::string line = t.substr(p, e == npos ? npos : e - p);
    const size_t u = line.find("ubo=0x");
    if (u != npos) {
      size_t h = u + 6;
      while (h < line.size() && std::isxdigit(static_cast<unsigned char>(line[h]))) ++h;
      if (h > u + 6) {
        const std::string old = line.substr(u, h - u);
        char made[32];
        std::snprintf(made, sizeof(made), "ubo=0x%llx", std::stoull(old.substr(6), nullptr, 16) | 8ull);
        for (size_t r = line.find(old); r != npos; r = line.find(old, r + std::strlen(made)))
          line.replace(r, old.size(), made);
      }
    }
    char tail[32];
    std::snprintf(tail, sizeof(tail), " txq=0x%llx", static_cast<unsigned long long>(mask));
    line += tail;
    t = t.substr(0, p) + line + (e == npos ? std::string() : t.substr(e));
    break;
  }
  return t;
}

// ------------------------------------------------------------------------------------------------------------------
// guardsel (ds2-nx, 2026-11-20): tools/deko3d_glsl_opt.py's pass_guardsel and its analysis _gs_analyse, the same text
// for the same input. The conditions are interned: a guard (c, polarity) is the int 2 * id(c) + polarity, a set of
// guards a sorted vector.

namespace {

using Gardes = std::vector<int>;  // sorted, unique

// _GS_TYPES at i: its end, or npos.
size_t FinTypeGs(const std::string& s, size_t i) {
  auto Dim = [&](size_t k) { return k < s.size() && s[k] >= '2' && s[k] <= '4'; };
  if (i < s.size() && (s[i] == 'b' || s[i] == 'i' || s[i] == 'u') && s.compare(i + 1, 3, "vec") == 0 && Dim(i + 4))
    return i + 5;
  if (s.compare(i, 3, "vec") == 0 && Dim(i + 3)) return i + 4;
  for (const char* w : {"float", "int", "uint", "bool"}) {
    const size_t n = std::strlen(w);
    if (s.compare(i, n, w) == 0) return i + n;
  }
  return npos;
}

// _GS_ASSIGN: ^([ \t]*)(?:TYPES )?(_\d+)((?:\.[xyzw]+)?) = (.*);$ — the variable and the start of the right side.
bool AffectationGs(const std::string& l, std::string& var, size_t& debut) {
  size_t i = 0;
  while (i < l.size() && (l[i] == ' ' || l[i] == '\t')) ++i;
  const size_t t = FinTypeGs(l, i);
  if (t != npos && t < l.size() && l[t] == ' ') i = t + 1;
  const size_t e = FinVariable(l, i);
  if (e == npos) return false;
  size_t k = e;
  if (k < l.size() && l[k] == '.') {
    size_t m = k + 1;
    while (m < l.size() && (l[m] == 'x' || l[m] == 'y' || l[m] == 'z' || l[m] == 'w')) ++m;
    if (m == k + 1) return false;
    k = m;
  }
  if (l.compare(k, 3, " = ") != 0) return false;
  if (l.size() < k + 4 || l.back() != ';') return false;
  var = l.substr(i, e - i);
  debut = k + 3;
  return true;
}

// _GS_DECL: ^\s*TYPES _\d+;$
bool DeclarationGs(const std::string& l) {
  size_t i = 0;
  while (i < l.size() && Blanc(l[i])) ++i;
  const size_t t = FinTypeGs(l, i);
  if (t == npos || t >= l.size() || l[t] != ' ') return false;
  const size_t e = FinVariable(l, t + 1);
  return e != npos && e + 1 == l.size() && l[e] == ';';
}

// \bmot\b somewhere in s
bool MotSeul(const std::string& s, const char* mot) {
  const size_t n = std::strlen(mot);
  for (size_t p = s.find(mot); p != npos; p = s.find(mot, p + 1))
    if ((p == 0 || !Mot(s[p - 1])) && (p + n == s.size() || !Mot(s[p + n]))) return true;
  return false;
}

// s is exactly _\d+
bool EstVariable(const std::string& s) { return !s.empty() && FinVariable(s, 0) == s.size(); }

struct SelectGs {
  std::string cond;
  size_t vrai_a, vrai_b, faux_a, faux_b, appel_a, appel_b;
};

// _gs_selects
std::vector<SelectGs> SelectsGs(const std::string& e, const std::unordered_set<std::string>& booleens) {
  std::vector<SelectGs> out;
  size_t i = 0;
  while (i < e.size()) {
    size_t fin = npos;
    bool dk = false;
    if (PasApresMotOuPoint(e, i)) {
      if (e.compare(i, 7, "dk_sel(") == 0) {
        fin = i + 7;
        dk = true;
      } else if (e.compare(i, 4, "mix(") == 0) {
        fin = i + 4;
      }
    }
    if (fin == npos) {
      ++i;
      continue;
    }
    const size_t debut = i;
    i = fin;
    const size_t op = fin - 1;
    const size_t cl = Fermante(e, op, '(', ')');
    if (cl == npos) continue;
    const std::vector<std::string> args = SplitArgs(e.substr(op + 1, cl - op - 1));
    if (args.size() != 3) continue;
    size_t sp[3][2], pos = op + 1;
    for (int k = 0; k < 3; ++k) {
      sp[k][0] = pos;
      sp[k][1] = pos + args[size_t(k)].size();
      pos += args[size_t(k)].size() + 1;
    }
    if (dk) {
      out.push_back({args[0], sp[1][0], sp[1][1], sp[2][0], sp[2][1], debut, cl + 1});
      continue;
    }
    const std::string sel = Strip(args[2]);
    // bvec[234]\((_\d+|true|false)\)
    std::string g;
    bool mm = false;
    if (sel.size() > 7 && sel.compare(0, 4, "bvec") == 0 && sel[4] >= '2' && sel[4] <= '4' && sel[5] == '(' &&
        sel.back() == ')') {
      g = sel.substr(6, sel.size() - 7);
      mm = EstVariable(g) || g == "true" || g == "false";
    }
    if (mm && (booleens.count(g) || g == "true" || g == "false"))
      out.push_back({g, sp[1][0], sp[1][1], sp[0][0], sp[0][1], debut, cl + 1});
    else if (booleens.count(sel))
      out.push_back({sel, sp[1][0], sp[1][1], sp[0][0], sp[0][1], debut, cl + 1});
  }
  return out;
}

Gardes Union(const Gardes& a, const Gardes& b) {
  Gardes o;
  o.reserve(a.size() + b.size());
  std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(o));
  return o;
}
Gardes Inter(const Gardes& a, const Gardes& b) {
  Gardes o;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(o));
  return o;
}
bool Contient(const Gardes& g, int x) { return std::binary_search(g.begin(), g.end(), x); }

struct AnalyseGs {
  size_t a = 0, b = 0;
  std::vector<std::string> lines;
  std::vector<std::string> ordre;                          // the assigned variables, in order of first assignment
  std::unordered_map<std::string, std::vector<int>> assigns;
  std::unordered_map<std::string, std::string> alias;
  std::unordered_set<std::string> booleens;
  std::unordered_map<std::string, int> ids;                // condition -> id
  std::unordered_map<std::string, int> single_cache;       // -1 unknown
  std::vector<std::vector<int>> imp;                       // guard -> the guards it implies (as added; a set)
  std::map<Gardes, Gardes> closure_cache;
  std::vector<Gardes> block_guards;
  struct Lu {
    bool affecte = false;
    std::string cible;
    size_t debut = 0;
  };
  std::vector<Lu> parsed;
  std::unordered_map<std::string, std::optional<Gardes>> guard;  // nullopt: top

  int Id(const std::string& c) {
    auto it = ids.find(c);
    if (it != ids.end()) return it->second;
    const int n = int(ids.size());
    ids.emplace(c, n);
    return n;
  }
  int Code(const std::string& c, bool pol) { return Id(c) * 2 + (pol ? 1 : 0); }

  std::string Norm(const std::string& c0) {
    std::string c = Unparen(c0);
    for (int n = 0; n < 100000; ++n) {
      auto it = alias.find(c);
      if (it == alias.end()) break;
      c = it->second;
    }
    return c;
  }
  long BlockClose(long k) {
    long d = 0;
    for (long e = k; e < long(lines.size()); ++e) {
      const std::string s = Strip(lines[size_t(e)]);
      if (s == "{") {
        ++d;
      } else if (s == "}") {
        if (--d == 0) return e;
      }
    }
    return -1;
  }
  bool BlockOf(long i, long& ouvre, long& ferme) {
    long depth = 0;
    for (long k = i - 1; k >= 0; --k) {
      const std::string s = Strip(lines[size_t(k)]);
      if (s == "}") {
        ++depth;
      } else if (s == "{") {
        if (depth == 0) {
          ouvre = k;
          ferme = BlockClose(k);
          return true;
        }
        --depth;
      }
    }
    return false;
  }
  bool Exclusive(long i, long j) {
    long o, f;
    if (!BlockOf(i, o, f) || o < 1 || !Commence(Strip(lines[size_t(o - 1)]), "if (")) return false;
    const long k = f + 1;
    if (k + 1 >= long(lines.size()) || Strip(lines[size_t(k)]) != "else" || Strip(lines[size_t(k + 1)]) != "{")
      return false;
    return k + 1 < j && j < BlockClose(k + 1);
  }
  bool Single(const std::string& c) {
    if (!EstVariable(c)) return false;
    auto it = single_cache.find(c);
    if (it != single_cache.end()) return it->second != 0;
    bool r = false;
    auto a2 = assigns.find(c);
    if (a2 != assigns.end()) {
      const std::vector<int>& idx = a2->second;
      r = idx.size() == 1 || (idx.size() == 2 && Exclusive(idx[0], idx[1]));
    }
    single_cache[c] = r ? 1 : 0;
    return r;
  }
  void AddImp(int k, int g) {
    if (size_t(k) >= imp.size()) imp.resize(size_t(k) + 1);
    std::vector<int>& v = imp[size_t(k)];
    if (std::find(v.begin(), v.end(), g) == v.end()) v.push_back(g);
  }
  bool HasImp(int k, int g) const {
    if (size_t(k) >= imp.size()) return false;
    const std::vector<int>& v = imp[size_t(k)];
    return std::find(v.begin(), v.end(), g) != v.end();
  }
  Gardes ClosureNow(const Gardes& gs) {
    std::vector<int> todo(gs.begin(), gs.end());
    std::unordered_set<int> out(gs.begin(), gs.end());
    while (!todo.empty()) {
      const int g = todo.back();
      todo.pop_back();
      if (size_t(g) >= imp.size()) continue;
      for (int h : imp[size_t(g)])
        if (out.insert(h).second) todo.push_back(h);
    }
    Gardes o(out.begin(), out.end());
    std::sort(o.begin(), o.end());
    return o;
  }
  const Gardes& Closure(const Gardes& gs) {
    auto it = closure_cache.find(gs);
    if (it != closure_cache.end()) return it->second;
    return closure_cache.emplace(gs, ClosureNow(gs)).first->second;
  }
};

// ^\s*bvec[234] V = bvec[234]\((_\d+|true|false)\);$ or ^\s*bool V = (_\d+)(?: && \1)?;$ : the alias.
bool AliasGs(const std::string& l, const std::string& v, std::string& vers) {
  size_t i = 0;
  while (i < l.size() && Blanc(l[i])) ++i;
  if (l.compare(i, 4, "bvec") == 0 && i + 4 < l.size() && l[i + 4] >= '2' && l[i + 4] <= '4') {
    const std::string mid = " " + v + " = bvec";
    size_t k = i + 5;
    if (l.compare(k, mid.size(), mid) != 0) return false;
    k += mid.size();
    if (k + 1 >= l.size() || l[k] < '2' || l[k] > '4' || l[k + 1] != '(') return false;
    k += 2;
    if (l.size() < k + 2 || l.compare(l.size() - 2, 2, ");") != 0) return false;
    const std::string g = l.substr(k, l.size() - 2 - k);
    if (!(EstVariable(g) || g == "true" || g == "false")) return false;
    vers = g;
    return true;
  }
  const std::string tete = "bool " + v + " = ";
  if (l.compare(i, tete.size(), tete) != 0) return false;
  const size_t k = i + tete.size();
  const size_t e = FinVariable(l, k);
  if (e == npos) return false;
  const std::string x = l.substr(k, e - k);
  if (l.compare(e, std::string::npos, ";") == 0 || l.compare(e, std::string::npos, " && " + x + ";") == 0) {
    vers = x;
    return true;
  }
  return false;
}

// ^\s*<tete>(.+);$ : the group, or false.
bool DroiteGs(const std::string& l, const std::string& tete, std::string& droite) {
  size_t i = 0;
  while (i < l.size() && Blanc(l[i])) ++i;
  if (l.compare(i, tete.size(), tete) != 0) return false;
  const size_t k = i + tete.size();
  if (l.size() < k + 2 || l.back() != ';') return false;
  droite = l.substr(k, l.size() - 1 - k);
  return true;
}

// `!?\(?(_\d+)` then one of the endings: the variable and whether the ! was there.
bool NonVariable(const std::string& s, size_t k, std::initializer_list<const char*> fins, bool& non, std::string& var) {
  non = k < s.size() && s[k] == '!';
  if (non) ++k;
  for (int paren = 1; paren >= 0; --paren) {  // \(? greedy first
    size_t q = k;
    if (paren) {
      if (q >= s.size() || s[q] != '(') continue;
      ++q;
    }
    const size_t e = FinVariable(s, q);
    if (e == npos) continue;
    for (const char* f : fins)
      if (s.compare(e, std::string::npos, f) == 0) {
        var = s.substr(q, e - q);
        return true;
      }
  }
  return false;
}

bool Analyser(const std::string& texte, AnalyseGs& an) {
  if (!CorpsMain(texte, an.a, an.b)) return false;
  const std::string body = texte.substr(an.a, an.b - an.a);
  if (MotSeul(body, "for") || MotSeul(body, "while") || MotSeul(body, "do")) return false;
  an.lines = Lignes(body);
  std::vector<std::string>& lines = an.lines;
  const long n = long(lines.size());
  // \b(?:bool|bvec[234]) (_\d+)\b over the whole text
  for (size_t p = texte.find('b'); p != npos; p = texte.find('b', p + 1)) {
    if (p > 0 && Mot(texte[p - 1])) continue;
    size_t k;
    if (texte.compare(p, 5, "bool ") == 0)
      k = p + 5;
    else if (texte.compare(p, 4, "bvec") == 0 && p + 5 < texte.size() && texte[p + 4] >= '2' && texte[p + 4] <= '4' &&
             texte[p + 5] == ' ')
      k = p + 6;
    else
      continue;
    const size_t e = FinVariable(texte, k);
    if (e == npos || (e < texte.size() && Mot(texte[e]))) continue;
    an.booleens.insert(texte.substr(k, e - k));
    p = e - 1;
  }
  for (long i = 0; i < n; ++i) {
    std::string v;
    size_t d;
    if (AffectationGs(lines[size_t(i)], v, d)) {
      auto it = an.assigns.find(v);
      if (it == an.assigns.end()) {
        an.ordre.push_back(v);
        an.assigns[v].push_back(int(i));
      } else {
        it->second.push_back(int(i));
      }
    }
  }
  for (const std::string& v : an.ordre) {
    const std::vector<int>& idx = an.assigns[v];
    std::string vers;
    if (idx.size() == 1 && AliasGs(lines[size_t(idx[0])], v, vers)) an.alias[v] = vers;
  }
  // as_float: ^\s*float V = float\((!?)\(?(_\d+)\)?\);$
  std::unordered_map<std::string, std::pair<std::string, bool>> as_float;
  for (const std::string& v : an.ordre) {
    const std::vector<int>& idx = an.assigns[v];
    if (idx.size() != 1) continue;
    std::string droite;
    if (!DroiteGs(lines[size_t(idx[0])], "float " + v + " = float(", droite)) continue;
    // droite is what follows "float(" up to the final ';' (excluded): !?\(?(_\d+)\)?\)
    bool non;
    std::string x;
    if (NonVariable(droite, 0, {")", "))"}, non, x)) as_float[v] = {x, !non};
  }
  auto IfGuard = [&](const std::string& l) -> std::optional<int> {
    size_t i = 0;
    while (i < l.size() && Blanc(l[i])) ++i;
    if (l.compare(i, 4, "if (") != 0) return std::nullopt;
    bool non;
    std::string x;
    if (NonVariable(l, i + 4, {")", "))"}, non, x)) {
      const std::string c = an.Norm(x);
      if (an.Single(c)) return an.Code(c, !non);
      return std::nullopt;
    }
    // if \((_\d+) == ([01])\.0\)
    const size_t e = FinVariable(l, i + 4);
    if (e == npos || l.compare(e, 4, " == ") != 0 || e + 5 >= l.size() || (l[e + 4] != '0' && l[e + 4] != '1') ||
        l.compare(e + 5, std::string::npos, ".0)") != 0)
      return std::nullopt;
    auto it = as_float.find(l.substr(i + 4, e - i - 4));
    if (it == as_float.end()) return std::nullopt;
    const std::string c = an.Norm(it->second.first);
    if (!an.Single(c)) return std::nullopt;
    return an.Code(c, it->second.second == (l[e + 4] == '1'));
  };
  // the guards of the if / else blocks around each line
  {
    std::vector<std::optional<int>> stack;
    std::optional<int> last_closed;
    for (long i = 0; i < n; ++i) {
      const std::string s = Strip(lines[size_t(i)]);
      if (s == "{") {
        const std::string prev = i ? Strip(lines[size_t(i - 1)]) : std::string();
        if (Commence(prev, "if ("))
          stack.push_back(IfGuard(lines[size_t(i - 1)]));
        else if (prev == "else" && last_closed)
          stack.push_back(*last_closed ^ 1);
        else
          stack.push_back(std::nullopt);
        last_closed.reset();
      } else if (s == "}") {
        if (!stack.empty()) {
          last_closed = stack.back();
          stack.pop_back();
        } else {
          last_closed.reset();
        }
      } else if (s != "else") {
        last_closed.reset();
      }
      Gardes g;
      for (const auto& x : stack)
        if (x) g.push_back(*x);
      std::sort(g.begin(), g.end());
      g.erase(std::unique(g.begin(), g.end()), g.end());
      an.block_guards.push_back(std::move(g));
    }
  }
  // implications between conditions
  struct Bras {
    std::string e;
    long i;
  };
  std::vector<std::pair<std::string, std::vector<Bras>>> two_arm;
  for (const std::string& v : an.ordre) {
    if (!an.Single(v)) continue;
    const std::vector<int>& idx = an.assigns[v];
    if (idx.size() == 1) {
      std::string droite;
      if (!DroiteGs(lines[size_t(idx[0])], "bool " + v + " = ", droite)) continue;
      const std::string e = Unparen(droite);
      auto Parts = [&](const std::string& sep, std::vector<std::string>& parts) {
        parts.clear();
        size_t a = 0;
        for (;;) {
          const size_t p = e.find(sep, a);
          parts.push_back(Unparen(e.substr(a, p == npos ? npos : p - a)));
          if (p == npos) break;
          a = p + sep.size();
        }
        for (const std::string& x : parts)
          if (!EstVariable(x)) return false;
        return true;
      };
      std::vector<std::string> parts;
      if (e.find(" && ") != npos && e.find(" || ") == npos && Parts(" && ", parts)) {
        for (const std::string& x0 : parts) {
          const std::string x = an.Norm(x0);
          if (an.Single(x)) an.AddImp(an.Code(v, true), an.Code(x, true));
        }
        continue;
      }
      if (e.find(" || ") != npos && e.find(" && ") == npos && Parts(" || ", parts)) {
        for (const std::string& x0 : parts) {
          const std::string x = an.Norm(x0);
          if (an.Single(x)) an.AddImp(an.Code(v, false), an.Code(x, false));
        }
        continue;
      }
      // !\(?(_\d+)\)?
      if (!e.empty() && e[0] == '!') {
        bool non;
        std::string x0;
        if (NonVariable(e, 1, {"", ")"}, non, x0) && !non) {
          const std::string x = an.Norm(x0);
          if (an.Single(x)) {
            an.AddImp(an.Code(v, true), an.Code(x, false));
            an.AddImp(an.Code(v, false), an.Code(x, true));
          }
        }
      }
    } else {
      std::vector<Bras> arms;
      bool tous = true;
      for (int i : idx) {
        std::string droite;
        if (DroiteGs(lines[size_t(i)], v + " = ", droite))
          arms.push_back({Unparen(droite), i});
        else
          tous = false;
      }
      if (tous) two_arm.emplace_back(v, std::move(arms));
    }
  }
  for (bool grown = true; grown;) {
    grown = false;
    for (const auto& [v, arms] : two_arm) {
      for (bool pol : {true, false}) {
        std::vector<Gardes> real;
        for (const Bras& br : arms) {
          if (br.e == (pol ? "false" : "true")) continue;  // `every`
          Gardes s;
          if (EstVariable(br.e) && an.Single(an.Norm(br.e))) s = Union(s, an.ClosureNow({an.Code(an.Norm(br.e), pol)}));
          long o, f;
          if (an.BlockOf(br.i, o, f) && o >= 1) {
            Gardes diff;
            const Gardes& g1 = an.block_guards[size_t(o)];
            const Gardes& g0 = an.block_guards[size_t(o - 1)];
            std::set_difference(g1.begin(), g1.end(), g0.begin(), g0.end(), std::back_inserter(diff));
            s = Union(s, an.ClosureNow(diff));
          }
          real.push_back(std::move(s));
        }
        Gardes common;
        if (!real.empty()) {
          common = real[0];
          for (size_t k = 1; k < real.size(); ++k) common = Inter(common, real[k]);
        }
        const int k = an.Code(v, pol);
        for (int g : common)
          if (!an.HasImp(k, g)) {
            an.AddImp(k, g);
            grown = true;
          }
      }
    }
  }
  // the reads of each variable: (the guards at the read, the variable the read's statement assigns or "")
  std::unordered_map<std::string, std::vector<std::pair<Gardes, std::string>>> uses;
  an.parsed.resize(size_t(n));
  for (long i = 0; i < n; ++i) {
    const std::string& ln = lines[size_t(i)];
    if (DeclarationGs(ln)) continue;
    std::string target;
    size_t start = 0;
    const bool m = AffectationGs(ln, target, start);
    const std::string expr = m ? ln.substr(start, ln.size() - 1 - start) : ln;
    const std::vector<SelectGs> sels = SelectsGs(expr, an.booleens);
    if (m) an.parsed[size_t(i)] = {true, target, start};
    std::vector<std::string> conds;
    for (const SelectGs& s : sels) conds.push_back(an.Norm(s.cond));
    for (size_t p = 0; p < expr.size();) {
      size_t e;
      if (expr[p] != '_' || !PasApresMotOuPoint(expr, p) || (e = FinVariable(expr, p)) == npos ||
          (e < expr.size() && Mot(expr[e]))) {
        ++p;
        continue;
      }
      Gardes g = an.block_guards[size_t(i)];
      bool dead = false;
      for (size_t k = 0; k < sels.size(); ++k) {
        const SelectGs& s = sels[k];
        const std::string& c = conds[k];
        if (c == "true" || c == "false") {
          const size_t lo = c == "true" ? s.faux_a : s.vrai_a, hi = c == "true" ? s.faux_b : s.vrai_b;
          dead = dead || (lo <= p && p < hi);
          continue;
        }
        if (!an.Single(c)) continue;
        int add = -1;
        if (s.vrai_a <= p && p < s.vrai_b)
          add = an.Code(c, true);
        else if (s.faux_a <= p && p < s.faux_b)
          add = an.Code(c, false);
        if (add >= 0 && !Contient(g, add)) g.insert(std::lower_bound(g.begin(), g.end(), add), add);
      }
      if (!dead) uses[expr.substr(p, e - p)].emplace_back(std::move(g), m ? target : std::string());
      p = e;
    }
  }
  auto Contradiction = [](const Gardes& s) {
    for (int x : s)
      if (Contient(s, x ^ 1)) return true;
    return false;
  };
  for (const std::string& v : an.ordre) an.guard[v] = std::nullopt;
  for (bool changed = true; changed;) {
    changed = false;
    for (const std::string& v : an.ordre) {
      std::optional<Gardes> acc;
      auto u = uses.find(v);
      if (u != uses.end()) {
        for (const auto& [g, target] : u->second) {
          const Gardes* s;
          Gardes tmp;
          if (!target.empty() && an.assigns.count(target)) {
            const std::optional<Gardes>& tg = an.guard[target];
            if (!tg) continue;
            s = &an.Closure(Union(g, *tg));
          } else {
            s = &an.Closure(g);
          }
          if (Contradiction(*s)) continue;
          if (!acc)
            acc = *s;
          else
            acc = Inter(*acc, *s);
        }
      }
      if (acc != an.guard[v]) {
        an.guard[v] = std::move(acc);
        changed = true;
      }
    }
  }
  return true;
}

}  // namespace

std::string GuardSel(const std::string& texte) {
  AnalyseGs an;
  if (!Analyser(texte, an)) return texte;
  int count = 0;
  for (size_t i = 0; i < an.parsed.size(); ++i) {
    const AnalyseGs::Lu& info = an.parsed[i];
    if (!info.affecte) continue;
    auto it = an.guard.find(info.cible);
    if (it == an.guard.end() || !it->second || it->second->empty()) continue;
    const Gardes& g = *it->second;
    std::string& ln = an.lines[i];
    std::string expr = ln.substr(info.debut, ln.size() - 1 - info.debut);
    for (bool again = true; again;) {
      again = false;
      for (const SelectGs& s : SelectsGs(expr, an.booleens)) {
        const std::string c = an.Norm(s.cond);
        auto id = an.ids.find(c);
        if (id == an.ids.end()) continue;
        std::string keep;
        if (Contient(g, id->second * 2 + 1))
          keep = expr.substr(s.vrai_a, s.vrai_b - s.vrai_a);
        else if (Contient(g, id->second * 2))
          keep = expr.substr(s.faux_a, s.faux_b - s.faux_a);
        else
          continue;
        expr = expr.substr(0, s.appel_a) + "(" + Strip(keep) + ")" + expr.substr(s.appel_b);
        ++count;
        again = true;
        break;
      }
    }
    ln = ln.substr(0, info.debut) + expr + ";";
  }
  if (!count) return texte;
  return texte.substr(0, an.a) + Joindre(an.lines) + texte.substr(an.b);
}

// ------------------------------------------------------------------------------------------------------------------
// earlykill and facesign (ds2-nx, 2026-11-20): renut_nx_ultimate_base's passes (tools/deko3d_glsl_opt.py, ported there
// with this chain's glslang names), the same text for the same input. Console out/console/ek1: GPU 28.84 -> 28.45 ms.

namespace {

// insert_globals: after the #version line and the comment / #extension / `#define dkh` lines after it.
std::string InsertGlobals(const std::string& text, const std::string& code) {
  std::vector<std::string> lines = Lignes(text);
  size_t k = 1;
  while (k < lines.size() && (Commence(lines[k], "//") || Commence(lines[k], "#extension") ||
                              Commence(lines[k], "#define dkh")))
    ++k;
  std::string c = code;
  while (!c.empty() && c.back() == '\n') c.pop_back();
  std::vector<std::string> add = Lignes(c);
  lines.insert(lines.begin() + long(std::min(k, lines.size())), add.begin(), add.end());
  return Joindre(lines);
}

// The word that starts at p (\w*), p at a word boundary.
size_t FinMot(const std::string& s, size_t p) {
  while (p < s.size() && Mot(s[p])) ++p;
  return p;
}

// _EK_NAME: (?<![\w.])(_\d+)\b, every one.
void NomsEk(const std::string& s, std::set<std::string>& out) {
  for (size_t p = 0; p < s.size(); ++p) {
    if (s[p] != '_' || !PasApresMotOuPoint(s, p)) continue;
    const size_t e = FinVariable(s, p);
    if (e == npos || (e < s.size() && Mot(s[e]))) continue;
    out.insert(s.substr(p, e - p));
    p = e - 1;
  }
}

// _EK_WRITE, _EK_DECL, _EK_INCR: the names a statement writes or declares.
void EcritsEk(const std::string& s, std::set<std::string>& out) {
  for (size_t p = 0; p < s.size(); ++p) {
    // (?<![\w.])(_\d+)(?:\.[xyzw]+|\[[^\]]*\])?\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)
    if (s[p] == '_' && PasApresMotOuPoint(s, p)) {
      const size_t e = FinVariable(s, p);
      if (e != npos) {
        size_t k = e;
        if (k < s.size() && s[k] == '.') {
          size_t m = k + 1;
          while (m < s.size() && std::strchr("xyzw", s[m]) && s[m]) ++m;
          if (m > k + 1) k = m;
        } else if (k < s.size() && s[k] == '[') {
          const size_t m = s.find(']', k + 1);
          if (m != npos) k = m + 1;
        }
        while (k < s.size() && Blanc(s[k])) ++k;
        if (k < s.size() && std::strchr("-+*/%&|^", s[k]) && s[k])
          ++k;
        else if (s.compare(k, 2, "<<") == 0 || s.compare(k, 2, ">>") == 0)
          k += 2;
        if (k < s.size() && s[k] == '=' && !(k + 1 < s.size() && s[k + 1] == '=')) out.insert(s.substr(p, e - p));
      }
    }
    // \b(?:float|int|uint|bool|[iub]?vec[234]|mat[234])\s+(_\d+)\b
    if (Mot(s[p]) && (p == 0 || !Mot(s[p - 1]))) {
      size_t t = npos;
      for (const char* w : {"float", "int", "uint", "bool"})
        if (s.compare(p, std::strlen(w), w) == 0) {
          t = p + std::strlen(w);
          break;
        }
      if (t == npos) {
        size_t q = p;
        if (s[q] == 'i' || s[q] == 'u' || s[q] == 'b') {
          if (s.compare(q + 1, 3, "vec") == 0) ++q;
        }
        if (s.compare(q, 3, "vec") == 0 && q + 3 < s.size() && s[q + 3] >= '2' && s[q + 3] <= '4')
          t = q + 4;
        else if (s.compare(p, 3, "mat") == 0 && p + 3 < s.size() && s[p + 3] >= '2' && s[p + 3] <= '4')
          t = p + 4;
      }
      if (t != npos && t < s.size() && Blanc(s[t])) {
        size_t v = t;
        while (v < s.size() && Blanc(s[v])) ++v;
        const size_t e = FinVariable(s, v);
        if (e != npos && (e == s.size() || !Mot(s[e]))) out.insert(s.substr(v, e - v));
      }
    }
  }
  // (?:\+\+|--)\s*(_\d+)|(_\d+)\s*(?:\+\+|--), non-overlapping from the left
  for (size_t p = 0; p < s.size();) {
    if (s.compare(p, 2, "++") == 0 || s.compare(p, 2, "--") == 0) {
      size_t v = p + 2;
      while (v < s.size() && Blanc(s[v])) ++v;
      const size_t e = FinVariable(s, v);
      if (e != npos) {
        out.insert(s.substr(v, e - v));
        p = e;
        continue;
      }
    }
    const size_t e = FinVariable(s, p);
    if (e != npos) {
      size_t k = e;
      while (k < s.size() && Blanc(s[k])) ++k;
      if (s.compare(k, 2, "++") == 0 || s.compare(k, 2, "--") == 0) {
        out.insert(s.substr(p, e - p));
        p = k + 2;
        continue;
      }
    }
    ++p;
  }
}

// _EK_BARRIER: a fetch, a derivative, a discard, an output...
bool BarriereEk(const std::string& s) {
  for (size_t p = 0; p < s.size(); ++p) {
    if (!Mot(s[p]) || (p > 0 && Mot(s[p - 1]))) continue;
    const size_t e = FinMot(s, p);
    const std::string w = s.substr(p, e - p);
    auto Pre = [&](const char* pre, bool plus) {
      const size_t n = std::strlen(pre);
      return w.compare(0, n, pre) == 0 && (!plus || w.size() > n);
    };
    if (Pre("texture", false) || Pre("texelFetch", false) || Pre("dFd", true) || Pre("fwidth", false) ||
        Pre("interpolateAt", true) || Pre("image", true) || Pre("atomic", true) || Pre("out_var_", true) ||
        w == "barrier" || w == "discard" || w == "return" || w == "gl_FragDepth" || w == "gl_SampleMask")
      return true;
    p = e - 1;
  }
  return false;
}

// ^(if|for|while|do|switch)\b
bool MotCle(const std::string& s) {
  for (const char* w : {"if", "for", "while", "do", "switch"}) {
    const size_t n = std::strlen(w);
    if (s.compare(0, n, w) == 0 && (s.size() == n || !Mot(s[n]))) return true;
  }
  return false;
}

// _ek_units
std::vector<std::vector<std::string>> UnitesEk(const std::string& body) {
  const std::vector<std::string> lines = Lignes(body);
  std::vector<std::vector<std::string>> units;
  std::vector<std::string> cur;
  long depth = 0;
  size_t i = 0;
  while (i < lines.size()) {
    const std::string& line = lines[i];
    const std::string s = Strip(line);
    cur.push_back(line);
    depth += long(std::count(line.begin(), line.end(), '{')) - long(std::count(line.begin(), line.end(), '}'));
    ++i;
    if (depth > 0) continue;
    if (s.empty() || Commence(s, "//") || Commence(s, "SPIRV_CROSS_") || Commence(s, "#")) {
      if (Commence(s, "#")) {
        units.push_back(std::move(cur));
        cur.clear();
      }
      continue;
    }
    if ((!s.empty() && s.back() == '{') || MotCle(s) || s == "else") {
      if (!s.empty() && s.back() == ';') {
        units.push_back(std::move(cur));
        cur.clear();
      }
      continue;
    }
    if (s == "}" || Commence(s, "} ")) {
      size_t j = i;
      while (j < lines.size() && Strip(lines[j]).empty()) ++j;
      if (j < lines.size()) {
        const std::string sj = Strip(lines[j]);
        if (sj.compare(0, 4, "else") == 0 && (sj.size() == 4 || !Mot(sj[4]))) continue;
      }
      units.push_back(std::move(cur));
      cur.clear();
      continue;
    }
    if (!s.empty() && s.back() == ';') {
      units.push_back(std::move(cur));
      cur.clear();
    }
  }
  if (!cur.empty()) units.push_back(std::move(cur));
  return units;
}

// _EK_TEST_1 at p (p at a '\n'): the match's end, the condition (group 2).
bool TestEk(const std::string& b, size_t p, size_t& fin, std::string& cond) {
  static constexpr char kFloat[] = "\n    float ";
  if (b.compare(p, sizeof(kFloat) - 1, kFloat) != 0) return false;
  size_t k = p + sizeof(kFloat) - 1;
  const size_t e = FinVariable(b, k);
  if (e == npos) return false;
  const std::string f = b.substr(k, e - k);
  static constexpr char kMid[] = " = uintBitsToFloat(g_UboShared_1.v[34].z);\n    if (";
  if (b.compare(e, sizeof(kMid) - 1, kMid) != 0) return false;
  const size_t c0 = e + sizeof(kMid) - 1;  // group 2 starts here
  static constexpr char kHead[] = "!((g_banjoAlphaFunc != 0u) ? ";
  if (b.compare(c0, sizeof(kHead) - 1, kHead) != 0) return false;
  const size_t eol = b.find('\n', c0);
  static constexpr char kPass[] = " : dk_alpha_pass(g_UboShared_1.v[34].w, ";
  for (size_t q = b.find(kPass, c0 + sizeof(kHead) - 1); q != npos && (eol == npos || q < eol);
       q = b.find(kPass, q + 1)) {
    const size_t v = q + sizeof(kPass) - 1;
    const size_t ve = FinVariable(b, v);
    if (ve == npos) continue;
    for (int sw = 1; sw >= 0; --sw) {
      size_t x = ve;
      if (sw) {
        if (x + 1 >= b.size() || b[x] != '.' || !std::strchr("xyzw", b[x + 1]) || !b[x + 1]) continue;
        x += 2;
      }
      const std::string tail = ", " + f + "))";
      if (b.compare(x, tail.size(), tail) != 0) continue;
      const size_t c1 = x + tail.size();  // group 2 ends here
      static constexpr char kEnd[] = ")\n    {\n        discard;\n    }\n";
      if (b.compare(c1, sizeof(kEnd) - 1, kEnd) != 0) continue;
      fin = c1 + sizeof(kEnd) - 1;
      cond = b.substr(c0, c1 - c0);
      return true;
    }
  }
  return false;
}

}  // namespace

std::string EarlyKill(const std::string& texte) {
  if (texte.find("SPIRV_CROSS_CONSTANT_ID_977") != npos) return texte;
  size_t a, b;
  if (!CorpsMain(texte, a, b)) return texte;
  const std::string body = texte.substr(a, b - a);
  if (body.find("g_UboShared_1.v[34]") == npos) return texte;  // the PC form: tools/deko3d_glsl_opt.py
  size_t m_start = npos, m_end = 0, count = 0;
  std::string cond;
  for (size_t p = body.find('\n'); p != npos;) {
    size_t fin;
    std::string c;
    if (TestEk(body, p, fin, c)) {
      if (!count) {
        m_start = p;
        m_end = fin;
        cond = c;
      }
      ++count;
      p = body.find('\n', fin);  // finditer: from the match's end
      if (p != npos && p < fin) p = fin;
      continue;
    }
    p = body.find('\n', p + 1);
  }
  if (count != 1) return texte;
  const std::string before = body.substr(0, m_start + 1);
  const std::string test = body.substr(m_start + 1, m_end - m_start - 1);
  const std::string after = body.substr(m_end);
  std::string bs = before;
  while (!bs.empty() && bs.back() == '\n') bs.pop_back();
  const std::vector<std::vector<std::string>> units = UnitesEk(bs);
  size_t total = 0;
  for (const auto& u : units) total += u.size();
  if (total != Lignes(bs).size()) return texte;
  struct Info {
    std::set<std::string> w, r;
    bool barrier;
  };
  std::vector<Info> info;
  for (const auto& u : units) {
    const std::string ut = Joindre(u);
    Info in;
    EcritsEk(ut, in.w);
    NomsEk(ut, in.r);
    size_t l = 0;
    while (l < ut.size() && Blanc(ut[l])) ++l;
    in.barrier = BarriereEk(ut) || (l < ut.size() && ut[l] == '#');
    info.push_back(std::move(in));
  }
  const size_t n = units.size();
  std::set<std::string> need;
  NomsEk(cond, need);
  auto Croise = [](const std::set<std::string>& x, const std::set<std::string>& y) {
    for (const std::string& s : x)
      if (y.count(s)) return true;
    return false;
  };
  std::vector<char> stay(n);
  for (size_t k = 0; k < n; ++k) stay[k] = info[k].barrier;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t k = n; k-- > 0;) {
      if (stay[k]) continue;
      const Info& ik = info[k];
      if (Croise(ik.w, need)) {
        stay[k] = 1;
        changed = true;
        continue;
      }
      for (size_t j = k + 1; j < n; ++j) {
        if (!stay[j]) continue;
        const Info& ij = info[j];
        if (Croise(ik.w, ij.r) || Croise(ij.w, ik.r) || Croise(ij.w, ik.w)) {
          stay[k] = 1;
          changed = true;
          break;
        }
      }
    }
  }
  std::vector<size_t> moved;
  for (size_t k = 0; k < n; ++k)
    if (!stay[k]) moved.push_back(k);
  if (moved.empty()) return texte;
  std::string tt = test;
  while (!tt.empty() && tt.back() == '\n') tt.pop_back();
  const std::vector<std::string> test_lines = Lignes(tt);
  std::vector<std::string> gated;
  for (size_t i = 1; i < test_lines.size(); ++i) {
    const std::string& l = test_lines[i];
    gated.push_back(Commence(l, "    ") ? "        " + l.substr(4) : l);
  }
  std::vector<std::string> out;
  for (size_t k = 0; k < n; ++k)
    if (stay[k]) out.insert(out.end(), units[k].begin(), units[k].end());
  out.push_back(test_lines[0]);
  out.push_back("    if (g_vivaKill)");
  out.push_back("    {");
  out.insert(out.end(), gated.begin(), gated.end());
  out.push_back("    }");
  for (size_t k : moved) out.insert(out.end(), units[k].begin(), units[k].end());
  out.push_back("    if (!g_vivaKill)");
  out.push_back("    {");
  out.insert(out.end(), gated.begin(), gated.end());
  out.push_back("    }");
  const std::string t2 = texte.substr(0, a) + Joindre(out) + "\n" + after + texte.substr(b);
  return InsertGlobals(t2, "#ifndef SPIRV_CROSS_CONSTANT_ID_977\n#define SPIRV_CROSS_CONSTANT_ID_977 1u\n#endif\n"
                           "const bool g_vivaKill = SPIRV_CROSS_CONSTANT_ID_977 != 0u;\n");
}

std::string FaceSign(const std::string& texte) {
  if (texte.find("gl_FrontFacing") == npos || texte.find("clamp(1.0 / (") == npos ||
      texte.find("SPIRV_CROSS_CONSTANT_ID_928") != npos)
    return texte;
  const std::string word = texte.find("uintBitsToFloat(g_UboShared_1.v[83].w)") != npos
                               ? "uintBitsToFloat(g_UboShared_1.v[83].w)"
                               : "uintBitsToFloat(g_UboShared.v[83u].w)";
  // float (_\d+) = WORD;   and   float (_\d+) = -(_\d+);
  std::set<std::string> hi;
  std::unordered_map<std::string, std::string> lo;
  for (size_t p = texte.find("float _"); p != npos; p = texte.find("float _", p + 1)) {
    const size_t v = p + 6;
    const size_t e = FinVariable(texte, v);
    if (e == npos || texte.compare(e, 3, " = ") != 0) continue;
    if (texte.compare(e + 3, word.size() + 1, word + ";") == 0) hi.insert(texte.substr(v, e - v));
  }
  for (size_t p = texte.find("float _"); p != npos; p = texte.find("float _", p + 1)) {
    const size_t v = p + 6;
    const size_t e = FinVariable(texte, v);
    if (e == npos || texte.compare(e, 4, " = -") != 0) continue;
    const size_t e2 = FinVariable(texte, e + 4);
    if (e2 == npos || e2 >= texte.size() || texte[e2] != ';') continue;
    const std::string h = texte.substr(e + 4, e2 - e - 4);
    if (hi.count(h)) lo[texte.substr(v, e - v)] = h;
  }
  static constexpr char kKey[] = "clamp(1.0 / (";
  std::string out;
  size_t i = 0;
  bool changed = false;
  for (;;) {
    const size_t j = texte.find(kKey, i);
    if (j == npos) break;
    const size_t open = j + sizeof(kKey) - 2;
    const size_t close = Fermante(texte, open, '(', ')');
    bool ok = false;
    size_t mend = 0;
    std::string l, h, expr;
    if (close != npos && close > 0) {
      expr = texte.substr(open, close + 1 - open);
      // \.x, (_\d+), (_\d+)\) >= 0\.0
      size_t k = close + 1;
      if (texte.compare(k, 4, ".x, ") == 0) {
        const size_t e1 = FinVariable(texte, k + 4);
        if (e1 != npos && texte.compare(e1, 2, ", ") == 0) {
          const size_t e2 = FinVariable(texte, e1 + 2);
          if (e2 != npos && texte.compare(e2, 8, ") >= 0.0") == 0) {
            l = texte.substr(k + 4, e1 - k - 4);
            h = texte.substr(e1 + 2, e2 - e1 - 2);
            mend = e2 + 8;
            auto it = lo.find(l);
            ok = expr.find("gl_FrontFacing") != npos && expr.find("gl_FragCoord") != npos && it != lo.end() &&
                 it->second == h;
          }
        }
      }
    }
    if (ok) {
      out.append(texte, i, j - i);
      out += "((g_sasrtFaceSign != 0u) ? ((floatBitsToUint(" + expr + ".x) >> 31u) == 0u) : (clamp(1.0 / " + expr +
             ".x, " + l + ", " + h + ") >= 0.0))";
      i = mend;
      changed = true;
    } else {
      out.append(texte, i, j + 1 - i);
      i = j + 1;
    }
  }
  if (!changed) return texte;
  out.append(texte, i, npos);
  return InsertGlobals(out, "#ifndef SPIRV_CROSS_CONSTANT_ID_928\n#define SPIRV_CROSS_CONSTANT_ID_928 1u\n#endif\n"
                            "const uint g_sasrtFaceSign = SPIRV_CROSS_CONSTANT_ID_928;\n");
}

int Appliquer(std::string& glsl, bool vertex) {
  int faites = 0;
  auto Passe = [&](std::string (*f)(const std::string&)) {
    std::string t = f(glsl);
    if (t != glsl) {
      glsl = std::move(t);
      ++faites;
    }
  };
  // ds2-nx (2026-11-19): tools/deko3d_glsl_opt.py's order (PASSES), the passes that change this chain's shaders.
  if (vertex) {
    Passe(VsZero);
    Passe(VsOut);
  } else {
    Passe(PsZero);
  }
  Passe(Pred);
  Passe(Bool01);
  Passe(Sel);
  if (!vertex) Passe(AlphaMask);
  Passe(IfMerge);
  Passe(DoWhile);
  Passe(SelSame);
  Passe(DeadComp);
  Passe(GuardSel);
  if (!vertex) Passe(Txq);
  // ds2-nx (2026-11-20): after the script's own passes, as there.
  if (!vertex) {
    Passe(EarlyKill);
    Passe(FaceSign);
  }
  return faites;
}

}  // namespace ds2::passes_glsl
