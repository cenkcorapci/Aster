#!/usr/bin/env bash
# Install / upgrade Milvus standalone (Helm) against shared MinIO.
# Always uninstall first so leftover pulsar/pulsarv3 from older values is gone.
set -euo pipefail

NS="${NS:-compare-milvus}"
RELEASE="${RELEASE:-milvus}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VALUES="${ROOT}/milvus/values.yaml"
if [[ "${PROFILE:-full}" == "smoke" ]]; then
  VALUES="${ROOT}/milvus/values-smoke.yaml"
fi

need() { command -v "$1" >/dev/null 2>&1 || { echo "missing: $1" >&2; exit 1; }; }

ensure_helm() {
  if command -v helm >/dev/null 2>&1; then
    return 0
  fi
  echo "==> helm not found — installing"
  if command -v brew >/dev/null 2>&1; then
    brew install helm
  else
    curl -fsSL https://raw.githubusercontent.com/helm/helm/main/scripts/get-helm-3 | bash
  fi
  need helm
}

ensure_helm
need kubectl

helm repo add milvus https://zilliztech.github.io/milvus-helm/ >/dev/null 2>&1 || true
helm repo update milvus >/dev/null

# Ensure MinIO bucket exists before Milvus starts writing.
kubectl -n "$NS" wait --for=condition=complete job/minio-init --timeout=180s || true

echo "==> purging previous Milvus release (drops leftover Pulsar stacks)"
helm uninstall "$RELEASE" -n "$NS" --wait --timeout 5m 2>/dev/null || true
# Belt-and-suspenders: chart upgrades can leave orphaned Pulsar STS around.
# Do NOT delete the standalone PVC here: the chart annotates it with
# helm.sh/resource-policy: keep, so a reinstall will not recreate it if
# we wipe it (standalone then stays Pending forever).
kubectl -n "$NS" delete sts,deploy,svc,job,cm,secret \
  -l "app.kubernetes.io/instance=${RELEASE}" --ignore-not-found --wait=false 2>/dev/null || true
kubectl -n "$NS" delete sts,deploy,svc,job,pvc \
  -l 'app in (pulsar,pulsarv3)' --ignore-not-found --wait=false 2>/dev/null || true
# Give the API a moment after mass deletes on a small kind cluster.
sleep 3

# PVC must be owned by Helm. A kept claim from an older chart (or a prior
# kubectl server-side apply) owns app.kubernetes.io/version and
# helm.sh/chart; Helm then refuses the install when those labels change.
# A missing PVC leaves standalone Pending.
render_milvus_pvc() {
  helm template "$RELEASE" milvus/milvus "${HELM_COMMON[@]}" \
    | awk 'BEGIN{p=0} /^---$/{if(p) exit} /^kind: PersistentVolumeClaim$/{p=1; print "---"; print prev; print; next} {if(p) print; else prev=$0}'
}

ensure_milvus_pvc() {
  local rendered
  rendered="$(render_milvus_pvc)"
  if ! printf '%s\n' "$rendered" | grep -q '^kind: PersistentVolumeClaim$'; then
    echo "failed to render milvus PVC from chart" >&2
    exit 1
  fi
  echo "==> adopting milvus PVC for Helm"
  printf '%s\n' "$rendered" | kubectl -n "$NS" apply \
    --server-side --force-conflicts --field-manager=helm -f -
  kubectl -n "$NS" annotate pvc milvus \
    meta.helm.sh/release-name="$RELEASE" \
    meta.helm.sh/release-namespace="$NS" \
    helm.sh/resource-policy=keep \
    --overwrite >/dev/null
}

echo "==> helm upgrade --install ${RELEASE} (standalone + external MinIO) values=$(basename "$VALUES")"
HELM_COMMON=(
  --namespace "$NS"
  --create-namespace
  -f "$VALUES"
  --set cluster.enabled=false
  --set standalone.messageQueue=rocksmq
  --set pulsar.enabled=false
  --set pulsarv3.enabled=false
  --set kafka.enabled=false
  --set woodpecker.enabled=false
  --set minio.enabled=false
  --set externalS3.enabled=true
  --set externalS3.host=aster-minio
  --set externalS3.port=9000
  --set externalS3.accessKey=asterbench
  --set externalS3.secretKey=asterbench-secret
  --set externalS3.bucketName=milvus-bucket
  --set externalS3.rootPath=files
  --set externalS3.useSSL=false
  --set externalS3.cloudProvider=minio
  --set etcd.replicaCount=1
  --set etcd.persistence.enabled=false
)
ensure_milvus_pvc
helm upgrade --install "$RELEASE" milvus/milvus \
  "${HELM_COMMON[@]}" \
  --timeout 15m \
  --wait=false
ensure_milvus_pvc

# A pod left Ready while terminating still matches kubectl wait. Count only
# live Ready pods, and treat a Ready standalone or proxy as serving.
milvus_live_ready() {
  kubectl -n "$NS" get pods -l "app.kubernetes.io/instance=${RELEASE}" -o json 2>/dev/null \
    | python3 -c '
import json,sys
want_standalone = sys.argv[1] == "standalone"
d=json.load(sys.stdin)
ready=0
serving=False
for p in d.get("items",[]):
  meta=p.get("metadata") or {}
  if meta.get("deletionTimestamp"):
    continue
  status=p.get("status") or {}
  if status.get("phase")!="Running":
    continue
  conds=status.get("conditions") or []
  if not any(c.get("type")=="Ready" and c.get("status")=="True" for c in conds):
    continue
  ready += 1
  labels=meta.get("labels") or {}
  if labels.get("component") in ("standalone", "proxy"):
    serving=True
  for c in (p.get("spec") or {}).get("containers") or []:
    for port in c.get("ports") or []:
      if port.get("containerPort")==19530:
        serving=True
if want_standalone:
  sys.exit(0 if serving else 1)
print(ready)
' "$1"
}

echo "==> waiting for milvus standalone"
for i in $(seq 1 90); do
  ready="$(milvus_live_ready count || echo 0)"
  echo "    running pods: ${ready} (attempt ${i})"
  if milvus_live_ready standalone; then
    echo "OK milvus standalone ready"
    exit 0
  fi
  sleep 10
done

echo "WARN: milvus not Ready within timeout; dumping pods" >&2
kubectl -n "$NS" get pods -o wide >&2 || true
kubectl -n "$NS" logs -l component=standalone --tail=40 >&2 || true
exit 1
