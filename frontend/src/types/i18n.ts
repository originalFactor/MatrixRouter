export interface I18nMessages {
  [key: string]: string;
}

export interface I18nParams {
  [key: string]: string | number | null | undefined;
}

export interface LocaleOption {
  value: string;
  label: string;
}
