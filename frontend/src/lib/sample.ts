/** Asks the upload page (when it is open) to load the bundled sample dataset. */
export const LOAD_SAMPLE_EVENT = 'pnbd-load-sample';

export interface Sample {
  url: string;
  title: string;
  about: string;
  /** Where the data comes from and on what terms. */
  source: string;
}

const MADE_UP = 'Made up by us';
const CDNOW = 'CDNOW data (Fader & Hardie), terms not stated';

/** The first one is what "Try the sample data" loads. */
export const SAMPLES: Sample[] = [
  { url: '/cdnow_sample.csv', title: 'CD store', about: '2,357 customers, 18 months', source: CDNOW },
  { url: '/samples/cdnow_full.csv', title: 'CD store, every customer', about: '23,570 customers, 18 months', source: CDNOW },
  { url: '/samples/grocery.csv', title: 'Grocery shop', about: 'no amounts, so no value figures', source: 'BTYDplus R package, GPL-3' },
  { url: '/samples/online_retail.csv', title: 'UK gift retailer', about: 'online orders, 2009 to 2011', source: 'UCI Online Retail II, CC BY 4.0' },
  { url: '/samples/marketplace.csv', title: 'Brazilian marketplace', about: 'large; almost everyone buys once', source: 'Olist, CC BY-NC-SA 4.0 (not for commercial use)' },
  { url: '/samples/coffee_shop.csv', title: 'Coffee shop', about: 'frequent small purchases', source: MADE_UP },
  { url: '/samples/subscription_box.csv', title: 'Subscription box', about: 'many customers who leave', source: MADE_UP },
  { url: '/samples/wholesale.csv', title: 'Wholesale supplier', about: 'few customers, large orders', source: MADE_UP },
  { url: '/samples/online_boutique.csv', title: 'Online boutique', about: 'occasional buyers', source: MADE_UP }
];
export const SAMPLE_URL = SAMPLES[0].url;
