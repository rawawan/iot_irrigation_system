# Contrôle local du jardin avec AWS IoT Core

Cette variante remplace les deux fonctions Lambda par `local_controller.py`, lancé sur le PC. AWS IoT Core reste le broker MQTT. Le contrôleur local reçoit la télémétrie, applique les seuils (20 %, 40 %, 70 %, 200 lux), publie l'état de la pompe et peut archiver chaque mesure dans S3. Athena/Glue et Grafana local peuvent continuer à lire cette archive.

```text
ESP32 ──MQTTS──> AWS IoT Core ──MQTTS──> contrôleur local
  ▲                                        │
  └────────────── commande MQTT ────────────┘
                                           ├──> S3 (optionnel)
                                           └──> copie JSONL locale
```

Le contrôleur doit rester lancé et le PC doit rester connecté pour la décision distante. Le firmware ESP32 ne calcule plus les décisions d'arrosage : il applique les commandes MQTT et conserve seulement la sécurité locale contre la pluie. Sans commande cloud valide pendant 90 secondes, il arrête la pompe.

Le contrôleur valide le schéma de télémétrie ESP32 (`device_id`, capteurs, états et modes) avant de décider. Un message de test ou incomplet est ignoré pour l'algorithme et déclenche une commande de pompe `OFF` par sécurité.

## 1. Créer le certificat dédié au contrôleur local

Le plus simple est de lancer le script depuis PowerShell à la racine du projet, dans le terminal où les identifiants LearnerLab sont actifs :

```powershell
.\cloud\provision-local-controller.ps1 -Region us-east-1
```

Le script crée une stratégie MQTT limitée aux deux topics du jardin, un certificat distinct du certificat ESP32, enregistre les fichiers dans `cloud/certs/`, l'attache à la stratégie et affiche l'endpoint à configurer. Le dossier des certificats est ignoré par Git. Garde la clé privée confidentielle. Le certificat de l'ESP32 garde sa propre stratégie.

Si le script affiche `AccessDenied`, LearnerLab refuse cette action et seul l'enseignant peut accorder `iot:CreatePolicy`, `iot:CreateKeysAndCertificate` et `iot:AttachPolicy`. Ne relance pas le script si les fichiers de certificat ont été créés; demande de l'aide pour attacher la stratégie à ce certificat existant.

## 1b. Certificat de l'ESP32

Il faut un certificat séparé pour l'ESP32. Après avoir renouvelé les identifiants temporaires LearnerLab si nécessaire, toujours depuis la racine du projet, exécute :

```powershell
.\cloud\provision-esp32.ps1 -Region us-east-1
```

Ce script crée une stratégie ESP32 limitée aux topics télémétrie/commande et génère `include/secrets.h` localement. Ne partage jamais ce fichier. Une fois créé, reconstruis puis relance Wokwi avec PlatformIO; l'ESP32 pourra publier ses mesures au contrôleur local.

## 2. Installer et lancer le contrôleur sur Windows

Dans PowerShell, à la racine du projet :

```powershell
py -m venv .venv-controller
.\.venv-controller\Scripts\Activate.ps1
py -m pip install -r cloud\requirements-local.txt
$env:AWS_IOT_ENDPOINT = "a1llpttuzw5rn9-ats.iot.us-east-1.amazonaws.com"
py cloud\local_controller.py
```

Vérifie que l'endpoint correspond toujours au compte et à la région utilisés. La région par défaut est `us-east-1`. Les certificats sont cherchés dans `cloud/certs/`. Si l'activation de l'environnement est bloquée par la politique PowerShell, lance directement `& .\.venv-controller\Scripts\python.exe cloud\local_controller.py` à la place de `py`.

Le programme archive par défaut dans `data/garden-telemetry.jsonl`. Pour envoyer aussi chaque mesure au bucket S3 déjà créé, définir le nom du bucket et démarrer le contrôleur depuis le terminal où les identifiants temporaires LearnerLab sont actifs :

```powershell
$env:GARDEN_ARCHIVE_BUCKET = "NOM_DU_BUCKET_ARCHIVE"
py cloud\local_controller.py
```

Le contrôleur conserve toujours une copie dans `data/garden-telemetry.jsonl`, puis tente l'envoi S3. Il utilise la chaîne standard d'identifiants AWS (profil AWS CLI ou variables de session) et n'enregistre pas les identifiants dans le projet. Si `s3:PutObject` est refusé, la commande MQTT et la copie locale continuent, mais Athena ne recevra pas ces mesures.

Commandes console pendant l'exécution : `PUMP ON`, `PUMP OFF`, `PUMP AUTO`, `LED ON`, `LED OFF`, `LED AUTO`, puis `QUIT` pour arrêter. Ces commandes sont publiées par le contrôleur sur AWS IoT Core; l'ESP32 ne les accepte plus directement au moniteur série. Le tableau de bord Grafana inclut maintenant un bouton pour basculer la lampe via le contrôleur local.

Le panneau Canvas « Commande de la lampe » dans Grafana bascule la LED par un appel HTTP local vers `http://127.0.0.1:8765/api/led/toggle`. Cette petite API est démarrée automatiquement avec le contrôleur, écoute uniquement sur l'ordinateur local, puis place la commande dans la file MQTT habituelle. Le navigateur Grafana et `local_controller.py` doivent donc tourner sur le même ordinateur. La pompe et ses automatismes ne sont pas modifiés par cette commande LED.

## 3. Seuils de décision

- Pluie détectée : pompe arrêtée en priorité.
- `PUMP ON` / `PUMP OFF` : commande manuelle, toujours protégée contre la pluie.
- Mode `AUTO`, humidité ≤ 20 % : arroser jusqu'à 40 %.
- Humidité ≥ 70 % : arrêter.
- Entre 20 % et 40 % : si la lumière est faible (< 200 lux), arroser jusqu'à 70 %.
- Sinon : pompe arrêtée.

Les seuils sont modifiables en arguments, par exemple `--very-low 18 --low 38 --good 72 --dark-lux 250`.

## 4. AWS, stockage et visualisation

Pour créer uniquement le bucket S3 d'archive, utiliser le modèle autonome
`cloud/s3-archive.yaml` dans AWS CloudFormation (Create stack → With new
resources → Upload a template file). Le nom du bucket est généré par AWS; le
modèle chiffre les objets au repos avec SSE-S3 et bloque l'accès public. Il ne
crée ni rôle IAM, ni règle MQTT, ni fonction Lambda. Après création, récupérer
la sortie `ArchiveBucketName` et la définir dans le terminal du contrôleur :

```powershell
$env:GARDEN_ARCHIVE_BUCKET = "NOM_DU_BUCKET_AFFICHE_DANS_CLOUDFORMATION"
```

Le rôle LearnerLab doit autoriser `s3:CreateBucket` et les réglages de sécurité
du bucket pour déployer le modèle, puis `s3:PutObject` sur
`arn:aws:s3:::NOM_DU_BUCKET/jardin/*` pour que le contrôleur archive les
mesures. Le contrôleur utilise les identifiants temporaires AWS CLI actifs.

Le modèle `template.yaml` ne crée plus de rôles IAM, fonctions Lambda ni règles IoT. Il ne garde que S3, Glue et Athena. Le contrôleur écrit directement dans le bucket d'archive avec les identifiants locaux. Grafana OSS dans `grafana/` utilise Athena comme source; son démarrage et ses variables restent décrits dans ce dépôt.

Le stack `sam-app` de la tentative précédente est en `CREATE_FAILED` avec rollback désactivé et des ressources partielles. SAM ne peut pas mettre à jour un stack en cet état comme une installation normale. Les ressources partielles (buckets et base/table Glue) ne doivent pas être supprimées avant d'avoir récupéré leurs noms et décidé si elles seront conservées. Le déploiement d'une nouvelle copie du modèle peut entrer en conflit avec la base Glue existante. Après vérification des noms et des droits, choisir soit la reprise de ces ressources, soit leur suppression contrôlée puis redéploiement.

Une fois l'archive alimentée, Athena utilise la base `jardin_intelligent`, la table `telemetry` et le groupe `jardin-intelligent`; requêtes prêtes dans `athena-queries.sql`. Les mesures locales du fichier JSONL ne sont pas visibles dans Athena tant que l'accès S3 n'est pas configuré.
