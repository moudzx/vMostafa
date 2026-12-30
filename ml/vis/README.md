# The machine learning results as charts

Some hosts are sick but not dead: they still answer, but have become slow. The
model estimates **how many times slower than normal the app in a VM is**, only
from what the hosts can measure. These charts show what it learned from, and how
good it is. The details are in [milestone 10](../../doc/milestones.md#milestone-10-how-slow-is-a-vm).

**In short:** the model sees much better than the rules whether a VM is slow, but
only for apps that it knows. It does not find sick hosts better. So the rules
decide, and the model only informs.

Purple is always what the chart is about. Everything to compare it with is grey.

## The data

165 runs in the fault lab, with 6 VMs on 3 simulated hosts: PostgreSQL, Redis and
Nginx, twice each. In every run something happens for 20 seconds, such as a fault
on one host, and a client measures the real response times: 6.4 million of them.

### 1. What one run looks like

![Response times of six VMs, before and during a slow disk](1-one-run.png)

### 2. Which fault hurts which app

![Slowdown for each fault and app](2-faults-and-apps.png)

Redis writes to its disk in the background, so a slow disk does not matter to it.
PostgreSQL waits for the disk after every change.

### 3. Many faults hurt nobody

![Runs with and without a slow app, for each fault](3-harmless-faults.png)

No app needed the memory that was taken away. So the model knows nothing about too
little memory.

## The results

All from 33 runs that the model had never seen, except charts 7 and 8.

### 4. Is this VM slow?

![Precision, recall and F1 of three methods](4-is-this-vm-slow.png)

### 5. How good is its number?

![Estimated and real slowdown](5-estimate-and-truth.png)

### 6. Is this host sick?

![Found, missed and false alarms of four methods](6-is-this-host-sick.png)

### 7. Apps that it has never seen

![F1 and error for unknown apps](7-unknown-apps.png)

### 8. What it looks at

![The most important signals](8-what-it-looks-at.png)

## Words

| Word | Meaning |
|---|---|
| Slow | The app needs at least 1.5 times as long as when it was healthy, with the same load |
| 95th percentile | 95% of the answers were faster than this |
| Precision | When it says "slow", how often is that right? |
| Recall | Of all slow moments, how many does it find? |
| F1 | One number for both, from 0 to 1. Higher is better. |

## Draw them again

```bash
python3 ml/vis/charts.py             # only the pictures, from numbers.json
```

It needs matplotlib. To calculate the numbers from the data, too (this needs
`build/ml`, which is not in git, and scikit-learn):

```bash
make build/replay build/modeltest
python3 ml/vis/calculate.py build/ml
```

`calculate.py` trains the model again with `ml/train.py`. Another version of
scikit-learn gives slightly different numbers. So these charts differ by up to
0.03 from the tables in milestone 10, for example 0.80 instead of 0.81 for Nginx.
