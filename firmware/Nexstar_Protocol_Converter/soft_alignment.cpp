#include "soft_alignment.h"

#include <math.h>

#include "logging.h"
#include "observer_time.h"
#include "position_cache.h"

namespace {
constexpr uint8_t MAX_ALIGNMENT_POINTS = 8;
constexpr double MIN_DISTINCT_STAR_DEG = 5.0;
constexpr double MAX_INITIAL_ERROR_DEG = 30.0;
constexpr double MAX_OUTLIER_RESIDUAL_DEG = 8.0;
constexpr uint8_t MIN_MODEL_POINTS = 3;
constexpr double VECTOR_EPSILON = 1e-8;

struct Vector3 {
  double x;
  double y;
  double z;
};

bool g_enabled = true;
uint8_t g_count = 0;
Vector3 g_true[MAX_ALIGNMENT_POINTS] = {};
Vector3 g_raw[MAX_ALIGNMENT_POINTS] = {};
double g_ra[MAX_ALIGNMENT_POINTS] = {};
double g_dec[MAX_ALIGNMENT_POINTS] = {};
String g_pointName[MAX_ALIGNMENT_POINTS];
double g_lastResidual = 0.0;

bool g_matrixValid = false;
double g_matrix[3][3] = {};

bool g_pendingGoto = false;
bool g_pendingGotoReady = false;
double g_pendingGotoRaDeg = 0.0;
double g_pendingGotoDecDeg = 0.0;
String g_pendingGotoName = "GOTO target";

Vector3 add(Vector3 a, Vector3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vector3 scale(Vector3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(Vector3 a, Vector3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vector3 cross(Vector3 a, Vector3 b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
          a.x * b.y - a.y * b.x};
}

bool normalize(Vector3 &v) {
  double n = sqrt(dot(v, v));
  if (!isfinite(n) || n < VECTOR_EPSILON) return false;
  v = scale(v, 1.0 / n);
  return true;
}

Vector3 altAzVector(double altDeg, double azDeg) {
  double alt = degToRad(altDeg);
  double az = degToRad(azDeg);
  return {cos(alt) * cos(az), cos(alt) * sin(az), sin(alt)};
}

void vectorToAltAz(Vector3 v, double &altDeg, double &azDeg) {
  normalize(v);
  altDeg = radToDeg(asin(constrain(v.z, -1.0, 1.0)));
  azDeg = normalizeAz(radToDeg(atan2(v.y, v.x)));
}

Vector3 applyMatrix(Vector3 v) {
  return {g_matrix[0][0] * v.x + g_matrix[0][1] * v.y + g_matrix[0][2] * v.z,
          g_matrix[1][0] * v.x + g_matrix[1][1] * v.y + g_matrix[1][2] * v.z,
          g_matrix[2][0] * v.x + g_matrix[2][1] * v.y + g_matrix[2][2] * v.z};
}

Vector3 applyTranspose(Vector3 v) {
  return {g_matrix[0][0] * v.x + g_matrix[1][0] * v.y + g_matrix[2][0] * v.z,
          g_matrix[0][1] * v.x + g_matrix[1][1] * v.y + g_matrix[2][1] * v.z,
          g_matrix[0][2] * v.x + g_matrix[1][2] * v.y + g_matrix[2][2] * v.z};
}

double separationDeg(Vector3 a, Vector3 b) {
  double c = constrain(dot(a, b), -1.0, 1.0);
  return radToDeg(acos(c));
}

bool makeBasis(Vector3 a, Vector3 b, Vector3 c, Vector3 basis[3]) {
  if (!normalize(a)) return false;
  b = add(b, scale(a, -dot(a, b)));
  if (!normalize(b)) return false;
  c = cross(a, b);
  if (!normalize(c)) return false;
  basis[0] = a;
  basis[1] = b;
  basis[2] = c;
  return true;
}

bool rebuildMatrix() {
  g_matrixValid = false;
  if (g_count < MIN_MODEL_POINTS) return false;

  Vector3 trueBasis[3];
  Vector3 rawBasis[3];
  if (!makeBasis(g_true[0], g_true[1], g_true[2], trueBasis) ||
      !makeBasis(g_raw[0], g_raw[1], g_raw[2], rawBasis)) {
    LOG_SET_W("Multipoint alignment matrix is degenerate");
    return false;
  }

  // R = rawBasis * transpose(trueBasis), the Taki-style frame transform.
  // Each basis vector is one corresponding column of its frame.  Therefore
  // R[row][col] is the sum of rawBasis[k][row] * trueBasis[k][col].
  for (uint8_t row = 0; row < 3; ++row) {
    for (uint8_t col = 0; col < 3; ++col) {
      const double raw0 = row == 0 ? rawBasis[0].x : (row == 1 ? rawBasis[0].y : rawBasis[0].z);
      const double raw1 = row == 0 ? rawBasis[1].x : (row == 1 ? rawBasis[1].y : rawBasis[1].z);
      const double raw2 = row == 0 ? rawBasis[2].x : (row == 1 ? rawBasis[2].y : rawBasis[2].z);
      const double true0 = col == 0 ? trueBasis[0].x : (col == 1 ? trueBasis[0].y : trueBasis[0].z);
      const double true1 = col == 0 ? trueBasis[1].x : (col == 1 ? trueBasis[1].y : trueBasis[1].z);
      const double true2 = col == 0 ? trueBasis[2].x : (col == 1 ? trueBasis[2].y : trueBasis[2].z);
      g_matrix[row][col] = raw0 * true0 + raw1 * true1 + raw2 * true2;
    }
  }
  g_matrixValid = true;
  return true;
}

Vector3 localResidual(Vector3 trueVector, bool targetDirection) {
  Vector3 correction = {0.0, 0.0, 0.0};
  double totalWeight = 0.0;
  for (uint8_t i = 3; i < g_count; ++i) {
    double distance = separationDeg(trueVector, g_true[i]);
    double weight = 1.0 / (1.0 + distance * distance / 100.0);
    Vector3 predicted = applyMatrix(g_true[i]);
    Vector3 residual = add(g_raw[i], scale(predicted, -1.0));
    if (!targetDirection) residual = applyTranspose(residual);
    correction = add(correction, scale(residual, weight));
    totalWeight += weight;
  }
  if (totalWeight > 0.0) correction = scale(correction, 1.0 / totalWeight);
  return correction;
}

void recomputeModel() { rebuildMatrix(); }

bool getRawObservation(double &altDeg, double &azDeg) {
  if (mountCurrentAltAzValid) {
    altDeg = mountCurrentAlt_deg;
    azDeg = mountCurrentAz_deg;
    return true;
  }
  if (mountCurrentRaDecValid) return raDecToAltAz(mountCurrentRA_deg, mountCurrentDec_deg, altDeg, azDeg);
  return false;
}
}

bool softAlignmentEnabled() { return g_enabled; }
void softAlignmentSetEnabled(bool enabled) { g_enabled = enabled; }

void softAlignmentClear() {
  g_count = 0;
  g_lastResidual = 0.0;
  g_matrixValid = false;
  g_pendingGoto = false;
  g_pendingGotoReady = false;
  LOG_SET_I("Multipoint alignment model cleared");
}

void softAlignmentMarkGoto(double raDeg, double decDeg, const String &name) {
  g_pendingGoto = true;
  g_pendingGotoReady = false;
  g_pendingGotoRaDeg = normalizeRA(raDeg);
  g_pendingGotoDecDeg = decDeg;
  g_pendingGotoName = name.length() ? name : String("GOTO target");
}

void softAlignmentCancelPendingGoto() {
  g_pendingGoto = false;
  g_pendingGotoReady = false;
}

void softAlignmentMarkGotoPositionReady(bool ready) {
  if (g_pendingGoto) g_pendingGotoReady = ready;
}

bool softAlignmentHasPendingGoto() { return g_pendingGoto; }
bool softAlignmentIsSyncReady() { return g_pendingGoto && g_pendingGotoReady; }
uint8_t softAlignmentPointCount() { return g_count; }
double softAlignmentMeanAltErrorDeg() { return 0.0; }
double softAlignmentMeanAzErrorDeg() { return 0.0; }
double softAlignmentLastResidualDeg() { return g_lastResidual; }
bool softAlignmentHasModel() { return g_count > 0; }
bool softAlignmentIsReady() { return g_matrixValid; }

bool softAlignmentRecordRaDec(double trueRaDeg, double trueDecDeg, String &message) {
  if (!siteValid || !timeValid) {
    message = "Valid site and time are required before recording alignment";
    return false;
  }

  double measuredAlt = 0.0;
  double measuredAz = 0.0;
  if (!getRawObservation(measuredAlt, measuredAz)) {
    message = "No valid cached mount position is available";
    return false;
  }
  double expectedAlt = 0.0;
  double expectedAz = 0.0;
  if (!raDecToAltAz(trueRaDeg, trueDecDeg, expectedAlt, expectedAz)) {
    message = "Could not convert the reference star to Alt/Az";
    return false;
  }

  Vector3 trueVector = altAzVector(expectedAlt, expectedAz);
  Vector3 rawVector = altAzVector(measuredAlt, measuredAz);
  for (uint8_t i = 0; i < g_count; ++i) {
    if (separationDeg(trueVector, g_true[i]) < MIN_DISTINCT_STAR_DEG) {
      message = "Sync point is too close to an existing point";
      return false;
    }
  }
  double initialError = separationDeg(trueVector, rawVector);
  if (g_count == 0 && initialError > MAX_INITIAL_ERROR_DEG) {
    message = "Alignment point rejected: initial error is implausibly large";
    return false;
  }
  if (g_count >= MAX_ALIGNMENT_POINTS) {
    for (uint8_t i = 1; i < MAX_ALIGNMENT_POINTS; ++i) {
      g_true[i - 1] = g_true[i]; g_raw[i - 1] = g_raw[i];
      g_ra[i - 1] = g_ra[i]; g_dec[i - 1] = g_dec[i]; g_pointName[i - 1] = g_pointName[i];
    }
    --g_count;
  }
  g_true[g_count] = trueVector;
  g_raw[g_count] = rawVector;
  g_ra[g_count] = normalizeRA(trueRaDeg);
  g_dec[g_count] = trueDecDeg;
  g_pointName[g_count] = g_pendingGotoName;
  ++g_count;
  recomputeModel();
  g_lastResidual = initialError;
  message = g_matrixValid ? "Multipoint alignment point added; " + String(g_count) + " points active"
                          : "Alignment point added; three non-degenerate points are required for the model";
  LOG_SET_I("Multipoint alignment point accepted: count=%u error=%.3f deg model=%s",
            g_count, initialError, g_matrixValid ? "ready" : "calibrating");
  return true;
}

String softAlignmentPointsJson() {
  String out = "[";
  for (uint8_t i = 0; i < g_count; ++i) {
    if (i) out += ",";
    String name = g_pointName[i];
    name.replace("\\", "\\\\"); name.replace("\"", "\\\"");
    out += "{\"name\":\"" + name + "\",\"raDeg\":" + String(g_ra[i], 6);
    out += ",\"decDeg\":" + String(g_dec[i], 6) + "}";
  }
  out += "]";
  return out;
}

bool softAlignmentRemovePoint(uint8_t index, String &message) {
  if (index >= g_count) { message = "Alignment point not found"; return false; }
  for (uint8_t i = index + 1; i < g_count; ++i) {
    g_true[i - 1] = g_true[i]; g_raw[i - 1] = g_raw[i];
    g_ra[i - 1] = g_ra[i]; g_dec[i - 1] = g_dec[i]; g_pointName[i - 1] = g_pointName[i];
  }
  --g_count; recomputeModel(); message = "Alignment point removed"; return true;
}

bool softAlignmentSyncPendingGoto(String &message) {
  if (!g_pendingGoto) { message = "Run a valid GOTO before Sync"; return false; }
  if (!g_pendingGotoReady) { message = "Wait for GOTO position verification before Sync"; return false; }
  bool ok = softAlignmentRecordRaDec(g_pendingGotoRaDeg, g_pendingGotoDecDeg, message);
  if (ok) { g_pendingGoto = false; g_pendingGotoReady = false; }
  return ok;
}

void softAlignmentCorrectObservedAltAz(double rawAltDeg, double rawAzDeg,
                                       double &trueAltDeg, double &trueAzDeg) {
  trueAltDeg = rawAltDeg; trueAzDeg = normalizeAz(rawAzDeg);
  if (!g_enabled || !g_matrixValid) return;
  Vector3 raw = altAzVector(rawAltDeg, rawAzDeg);
  Vector3 corrected = applyTranspose(raw);
  corrected = add(corrected, localResidual(corrected, false));
  vectorToAltAz(corrected, trueAltDeg, trueAzDeg);
  trueAltDeg = clampAlt(trueAltDeg);
}

void softAlignmentCorrectTargetAltAz(double trueAltDeg, double trueAzDeg,
                                     double &rawAltDeg, double &rawAzDeg) {
  rawAltDeg = trueAltDeg; rawAzDeg = normalizeAz(trueAzDeg);
  if (!g_enabled || !g_matrixValid) return;
  Vector3 trueVector = altAzVector(trueAltDeg, trueAzDeg);
  Vector3 corrected = add(applyMatrix(trueVector), localResidual(trueVector, true));
  vectorToAltAz(corrected, rawAltDeg, rawAzDeg);
  rawAltDeg = clampAlt(rawAltDeg);
}

void softAlignmentCorrectTargetRaDec(double trueRaDeg, double trueDecDeg,
                                     double &rawRaDeg, double &rawDecDeg) {
  rawRaDeg = normalizeRA(trueRaDeg); rawDecDeg = trueDecDeg;
  if (!g_enabled || !g_matrixValid) return;
  double trueAlt = 0.0, trueAz = 0.0, rawAlt = 0.0, rawAz = 0.0;
  if (!raDecToAltAz(trueRaDeg, trueDecDeg, trueAlt, trueAz)) return;
  softAlignmentCorrectTargetAltAz(trueAlt, trueAz, rawAlt, rawAz);
  if (!altAzToRaDec(rawAlt, rawAz, rawRaDeg, rawDecDeg)) {
    rawRaDeg = normalizeRA(trueRaDeg); rawDecDeg = trueDecDeg;
  }
}

String softAlignmentStatusText() {
  String s = g_enabled ? "Multipoint enabled" : "Multipoint disabled";
  s += ", points=" + String(g_count);
  s += g_matrixValid ? ", Taki-style matrix active" : ", calibrating (3 points required)";
  s += ", last residual=" + String(g_lastResidual, 3) + " deg";
  if (g_pendingGoto) s += g_pendingGotoReady ? ", Sync ready" : ", waiting for GOTO verification";
  return s;
}
