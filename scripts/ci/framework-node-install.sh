#!/usr/bin/env bash
# 빌드·시험이 읽는 zlink-wire(framework/runtime/wire)를 먼저 가져온다(zlink#6532).
bash ../../../scripts/wire/fetch-wire.sh
npm ci
