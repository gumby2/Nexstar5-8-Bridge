#pragma once

#include <Arduino.h>

// Session-only INDI-style multipoint alignment for an Alt-Az NexStar mount.
// The model stores celestial and raw telescope direction vectors and applies
// a frame transform plus localized residual correction. It does not touch the
// mount poller or command framing.
bool softAlignmentEnabled();
void softAlignmentSetEnabled(bool enabled);
void softAlignmentClear();
void softAlignmentMarkGoto(double raDeg, double decDeg, const String &name = String("GOTO target"));
void softAlignmentCancelPendingGoto();
void softAlignmentMarkGotoPositionReady(bool ready);
bool softAlignmentHasPendingGoto();
bool softAlignmentIsSyncReady();
bool softAlignmentSyncPendingGoto(String &message);
uint8_t softAlignmentPointCount();
double softAlignmentMeanAltErrorDeg();
double softAlignmentMeanAzErrorDeg();
double softAlignmentLastResidualDeg();
bool softAlignmentHasModel();
bool softAlignmentIsReady();
String softAlignmentPointsJson();
bool softAlignmentRemovePoint(uint8_t index, String &message);

bool softAlignmentRecordRaDec(double trueRaDeg, double trueDecDeg, String &message);
void softAlignmentCorrectObservedAltAz(double rawAltDeg, double rawAzDeg,
                                       double &trueAltDeg, double &trueAzDeg);
void softAlignmentCorrectTargetAltAz(double trueAltDeg, double trueAzDeg,
                                     double &rawAltDeg, double &rawAzDeg);
void softAlignmentCorrectTargetRaDec(double trueRaDeg, double trueDecDeg,
                                     double &rawRaDeg, double &rawDecDeg);

String softAlignmentStatusText();
